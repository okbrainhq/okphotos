/* md_original.c - app_open_original of a served Go library (md_original.h).
 *
 * Order, as the Go daemon's develop.CacheSource (internal/develop/source.go) with
 * storageapi.FetchOriginal and InboxOriginal (internal/server/storageapi/develop.go):
 *   1. an asset not stored yet (tier ''): its inbox copy STATE/inbox/<import_id>/<sha>.<ext> (the
 *      name of its store operation when it has one), when its size is the catalog's;
 *   2. the SSD copy CACHE/originals/ab/cd/<sha>.<ext>, when its size is the catalog's;
 *   3. the file fetched once from a tier root that holds it: a local working/picked directory
 *      (opened confined, its marker checked: app_root_dirfd) or an authorized okdisk:// root
 *      (app_root_okdisk: every call is guarded by the server against this library's marker), read
 *      front to back through the storage engine's tier helpers (st_t_fetch_fd) into a private file
 *      on the cache disk, and used only when its length and SHA-256 are the catalog's.
 *
 * Identity. Everything is keyed by the FILE hash (coalesce(file_sha256, sha256): a duplicate's
 * file_sha256, never its own rendition sha256) and judged against catalog rows that hold that
 * file: rows with copy_of NULL (masters and duplicates) whose file hash is sha_hex. A hash no
 * row holds is never served (-ENOENT). The caller's tier/stored_path is tried first, then every
 * other stored row of the same file (the same bytes, verified), so a file the storage engine
 * moved meanwhile (promote, demote, move) is still found. The inbox name must be
 * <import_id>/<sha>.<ext> of the row.
 *
 * Reuse. With room for it under config.json cache.originals_cap_bytes, a fetched file is
 * published as the SSD copy (temp `.md-<rand>.tmp` 0600 in the entry's own directory, fsync,
 * rename without replacing, fsync of the directory; directories 0700, no symlink followed), so
 * the next reader takes step 2, and the originals kind is trimmed back to its cap
 * (st_cache_trim_originals, the storage engine's LRU eviction). An existing SSD copy of the wrong
 * size is not used, and is replaced only while it is still that same file; temp files a crash left
 * there go once they are 15 minutes old. Without room (cap 0,
 * okphotosd's default: originals are "on demand only") the verified file is an unlinked private
 * file whose descriptor is returned: nothing is left on the disk, as Go evicts an original of
 * cap 0 once its reader releases it. Concurrent readers of one file wait for the one fetching it
 * (a per-hash flight) and then reuse what it published. Nothing is written below STATE, and no
 * catalog row is changed (Go's develop fetch does not change local_state either).
 *
 * Locks. a->mu only around the catalog lookup; nothing is held while a root is read or the
 * network is used (app.h). Errors (negated errno): -ENOENT nothing holds the file, -EHOSTDOWN its
 * root is offline / unauthorized / foreign, -EBADMSG the only copies found do not match the
 * catalog (verify the library), another value an I/O problem. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "md_original.h"

#include "go_config.h"
#include "od_client.h"
#include "plat.h"
#include "st_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MD_MAX_ROWS 16
#define MD_TMP_PREFIX ".md-"
#define MD_TMP_TTL 900 /* seconds: a temp file older than this is a crash's leftover */

/* ---- the rows that hold a file -------------------------------------------------------------- */

typedef struct md_row {
    long long id, size;
    char tier[16];
    char stored_path[PATH_MAX];
    char inbox[PATH_MAX]; /* tier '': <import_id>/<sha>.<ext> to try, "" when none */
    char inbox2[PATH_MAX];
} md_row;

static int lower_hex64(const char *s)
{
    if (!s || strlen(s) != 64) return 0;
    for (int i = 0; i < 64; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return 1;
}

/* <import_id>/<sha>.<anything>: one clean directory and a name of this file's hash. */
static int inbox_name_ok(const char *rel, const char *import_id, const char *sha)
{
    size_t il = strlen(import_id);
    if (!il || !st_rel_ok(rel, 0) || strncmp(rel, import_id, il) != 0 || rel[il] != '/') return 0;
    const char *base = rel + il + 1;
    return !strchr(base, '/') && strncmp(base, sha, 64) == 0 && base[64] == '.' && base[65];
}

/* The rows (copy_of NULL) whose file hash is sha: the caller's place first, live before trashed.
 * Count, or -1 on an SQLite error. */
static int md_rows(app *a, const char *sha, const char *tier, const char *stored_path, const char *ext, md_row *out, int max)
{
    uint8_t raw[32];
    if (st_unhex(sha, raw, 32) != 0) return 0;
    int n = -1;
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st = NULL;
    if (a->db && sqlite3_prepare_v2(a->db,
                                    "SELECT a.id, a.size, a.tier, ifnull(a.stored_path, ''), ifnull(a.import_id, ''),"
                                    " ifnull((SELECT o.src FROM ops o WHERE o.asset_id = a.id AND o.kind = 'store'"
                                    "   AND o.src_root = 'inbox' ORDER BY o.id DESC LIMIT 1), '')"
                                    " FROM assets a WHERE a.copy_of IS NULL"
                                    " AND ((a.file_sha256 IS NULL AND a.sha256 = ?1) OR a.file_sha256 = ?1)"
                                    " ORDER BY (a.tier = ?2 AND a.stored_path = ?3) DESC, a.trashed_at IS NOT NULL, a.id LIMIT ?4",
                                    -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, raw, 32, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, tier ? tier : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, stored_path ? stored_path : "", -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 4, max);
        int s;
        n = 0;
        while (n < max && (s = sqlite3_step(st)) == SQLITE_ROW) {
            md_row *r = &out[n];
            memset(r, 0, sizeof *r);
            r->id = sqlite3_column_int64(st, 0);
            r->size = sqlite3_column_int64(st, 1);
            const char *t = (const char *)sqlite3_column_text(st, 2);
            const char *sp = (const char *)sqlite3_column_text(st, 3);
            const char *imp = (const char *)sqlite3_column_text(st, 4);
            const char *src = (const char *)sqlite3_column_text(st, 5);
            snprintf(r->tier, sizeof r->tier, "%s", t ? t : "");
            if (sp && strlen(sp) < sizeof r->stored_path) snprintf(r->stored_path, sizeof r->stored_path, "%s", sp);
            if (!r->tier[0] && imp && imp[0]) {
                if (src && inbox_name_ok(src, imp, sha) && strlen(src) < sizeof r->inbox)
                    snprintf(r->inbox, sizeof r->inbox, "%s", src);
                char derived[PATH_MAX];
                if (snprintf(derived, sizeof derived, "%s/%s.%s", imp, sha, ext) < (int)sizeof derived &&
                    inbox_name_ok(derived, imp, sha) && strcmp(derived, r->inbox) != 0)
                    snprintf(r->inbox2, sizeof r->inbox2, "%s", derived);
            }
            n++;
        }
        if (n < max && s != SQLITE_DONE && s != SQLITE_ROW) n = -1;
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&a->mu);
    return n;
}

/* ---- cooperative cancellation --------------------------------------------------------------- */

void md_cancel_init(md_cancel *c)
{
    memset(c, 0, sizeof *c);
    pthread_mutex_init(&c->mu, NULL);
}

void md_cancel_destroy(md_cancel *c)
{
    pthread_mutex_destroy(&c->mu);
}

void md_cancel_request(md_cancel *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    c->cancelled = 1;
    if (c->od) od_cancel(c->od);
    pthread_mutex_unlock(&c->mu);
}

int md_cancel_requested(md_cancel *c)
{
    if (!c) return 0;
    pthread_mutex_lock(&c->mu);
    int r = c->cancelled;
    pthread_mutex_unlock(&c->mu);
    return r;
}

static int md_cancel_cb(void *cu)
{
    return md_cancel_requested((md_cancel *)cu) || app_stopping();
}

/* ---- one fetch per file at a time ----------------------------------------------------------- */

typedef struct md_flight {
    struct md_flight *next;
    char key[96];
} md_flight;

static pthread_mutex_t fl_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fl_cv;
static pthread_once_t fl_once = PTHREAD_ONCE_INIT;
static md_flight *fl_head;

static void fl_init(void) { app_cond_init_mono(&fl_cv); }

static int flight_begin(md_flight *f, const char *key, md_cancel *cancel)
{
    pthread_once(&fl_once, fl_init);
    snprintf(f->key, sizeof f->key, "%s", key);
    pthread_mutex_lock(&fl_mu);
    for (;;) {
        if (cancel && (md_cancel_requested(cancel) || app_stopping())) {
            pthread_mutex_unlock(&fl_mu);
            return -ECANCELED;
        }
        md_flight *o = fl_head;
        while (o && strcmp(o->key, f->key) != 0) o = o->next;
        if (!o) break;
        if (cancel) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            long ns = ts.tv_nsec + 25000000L; /* 25 ms */
            ts.tv_sec += ns / 1000000000L;
            ts.tv_nsec = ns % 1000000000L;
            app_cond_timedwait_mono(&fl_cv, &fl_mu, &ts);
        } else {
            pthread_cond_wait(&fl_cv, &fl_mu);
        }
    }
    f->next = fl_head;
    fl_head = f;
    pthread_mutex_unlock(&fl_mu);
    return 0;
}

static void flight_end(md_flight *f)
{
    pthread_mutex_lock(&fl_mu);
    for (md_flight **pp = &fl_head; *pp; pp = &(*pp)->next)
        if (*pp == f) {
            *pp = f->next;
            break;
        }
    pthread_cond_broadcast(&fl_cv);
    pthread_mutex_unlock(&fl_mu);
}

/* ---- local copies ---------------------------------------------------------------------------- */

/* A regular file of exactly size bytes, opened below the directory of d without following a
 * symlink: fd; -ENOENT absent; -ESTALE present with another size; another negated errno. */
static int open_sized(app *a, app_dir d, const char *rel, long long size)
{
    int fd = app_open_in(a, d, rel, 'f');
    if (fd < 0) return fd;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = -errno;
        close(fd);
        return e;
    }
    if (!S_ISREG(st.st_mode) || (long long)st.st_size != size) {
        close(fd);
        return -ESTALE;
    }
    return fd;
}

/* <cache>/originals/ab/cd, created 0700 where missing; no symlink followed. fd or -errno. */
static int bucket_open(app *a, const char *sha, int create)
{
    char ab[3] = {sha[0], sha[1], 0}, cd[3] = {sha[2], sha[3], 0};
    const char *comp[3] = {"originals", ab, cd};
    if (!a->cache_dir) return -ENOENT;
    int fd = open(a->cache_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -errno;
    for (int i = 0; i < 3; i++) {
        int nfd = openat(fd, comp[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd < 0 && errno == ENOENT && create && (mkdirat(fd, comp[i], 0700) == 0 || errno == EEXIST))
            nfd = openat(fd, comp[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int e = nfd < 0 ? -errno : 0;
        close(fd);
        if (nfd < 0) return e;
        fd = nfd;
    }
    return fd;
}

/* A private file to fetch into: named `.md-<rand>.tmp` in dirfd when name is set (the caller
 * renames it), else unlinked at once (O_TMPFILE where the filesystem has it). fd or -errno. */
static int private_file(int dirfd, char name[48])
{
    if (!name) return app_open_tmpfile_at(dirfd);
    for (int tries = 0; tries < 16; tries++) {
        unsigned char r[8];
        if (app_random_bytes(r, sizeof r) != 0) return -EIO;
        snprintf(name, 48, MD_TMP_PREFIX "%02x%02x%02x%02x%02x%02x%02x%02x.tmp", r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
        int fd = openat(dirfd, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) return fd;
        if (errno != EEXIST) return -errno;
    }
    return -EEXIST;
}

/* ---- a tier root ----------------------------------------------------------------------------- */

static int md_err(int st)
{
    switch (st) {
    case ST_E_OFFLINE:
    case ST_E_FOREIGN: return -EHOSTDOWN;
    case ST_E_HASH: return -EBADMSG;
    case ST_E_SHORT: return -EIO;
    case ST_E_CANCEL: return -ECANCELED;
    case ST_E_BADPATH: return -EINVAL;
    case ST_E_TYPE: return -ELOOP; /* a symlink, directory or special file where the original should be */
    case ST_E_RENAME: return -EIO;
    }
    return st < 0 && st > -4096 ? st : -EIO;
}

/* Opens the tier root of row r for reading: local (confined, marker checked) or okdisk
 * (authorized, server-guarded identity). For okdisk://, skips the separate marker-probe RTT
 * because app_root_okdisk binds library_id + role and the server enforces the marker on every
 * file GET (409 offline -> ST_E_OFFLINE -> -EHOSTDOWN). 0 with *root set, or -errno. */
static int root_open(app *a, const md_row *r, st_root *root, int *remote)
{
    memset(root, 0, sizeof *root);
    root->fd = -1;
    *remote = 0;
    int role = go_role_index(r->tier);
    if (role != GO_WORKING && role != GO_PICKED) return -ENOENT;
    if (!r->stored_path[0] || !st_rel_ok(r->stored_path, 0)) return -ENOENT;
    if (!a->go) return -EIO;
    go_file *f = malloc(sizeof *f);
    if (!f) return -ENOMEM;
    go_store_get(a->go, f);
    int set = f->root_set[role];
    int is_od = set && strncmp(f->root[role], "okdisk://", 9) == 0;
    free(f);
    if (!set) return -ENOENT;
    snprintf(root->role, sizeof root->role, "%s", r->tier);
    root->state = ST_ONLINE;
    if (is_od) {
        char err[256];
        root->od = app_root_okdisk(a, r->tier, err, sizeof err);
        if (!root->od) {
            fprintf(stderr, "okphotos: original %s: the %s root: %s\n", r->stored_path, r->tier, err);
            return -EHOSTDOWN;
        }
        *remote = 1;
        return 0;
    }
    root->fd = app_root_dirfd(a, r->tier);
    return root->fd >= 0 ? 0 : root->fd;
}

static void root_close(st_root *root)
{
    if (root->od) od_close(root->od);
    if (root->fd >= 0) close(root->fd);
    root->od = NULL;
    root->fd = -1;
}

/* The originals cap of config.json, or -1 when it cannot be read. */
static long long originals_cap(app *a)
{
    if (!a->go) return -1;
    go_file *f = malloc(sizeof *f);
    if (!f) return -1;
    go_store_get(a->go, f);
    long long cap = f->s.originals_cap;
    free(f);
    return cap;
}

/* Fetches row r's file into fd (truncated first) and checks it against the catalog's size and
 * the file hash. sync_file: fsync fd before returning (only needed when publishing to SSD cache,
 * not for an unlinked anonymous temp file). 0, or -errno (-EBADMSG: the root's copy is not this file,
 * -ECANCELED: cooperative cancellation). */
static int fetch_row(app *a, const md_row *r, const uint8_t want[32], int fd, int sync_file, md_cancel *cancel)
{
    if (cancel && (md_cancel_requested(cancel) || app_stopping())) return -ECANCELED;
    st_root root;
    int remote = 0;
    int e = root_open(a, r, &root, &remote);
    if (e) return e;
    if (ftruncate(fd, 0) != 0 || lseek(fd, 0, SEEK_SET) != 0) {
        int en = -errno;
        root_close(&root);
        return en;
    }
    if (cancel) {
        pthread_mutex_lock(&cancel->mu);
        if (cancel->cancelled || app_stopping()) {
            pthread_mutex_unlock(&cancel->mu);
            root_close(&root);
            return -ECANCELED;
        }
        cancel->od = root.od;
        pthread_mutex_unlock(&cancel->mu);
    }
    uint8_t got[32];
    int64_t n = 0;
    int st = st_t_fetch_fd(&root, r->stored_path, fd, got, &n, cancel ? md_cancel_cb : NULL, cancel);
    if (cancel) {
        pthread_mutex_lock(&cancel->mu);
        cancel->od = NULL;
        pthread_mutex_unlock(&cancel->mu);
    }
    root_close(&root);
    if (st == ST_E_CANCEL || (cancel && md_cancel_requested(cancel))) return -ECANCELED;
    if (st) {
        e = md_err(st);
        fprintf(stderr, "okphotos: original %s:%s: cannot be read from its %s root: %s\n", r->tier, r->stored_path,
                remote ? "okdisk" : "local", strerror(-e));
        return e;
    }
    if (n != r->size || memcmp(got, want, 32) != 0) {
        fprintf(stderr,
                "okphotos: original %s:%s: the root's copy does not match asset %lld's size and SHA-256 (verify the library)\n",
                r->tier, r->stored_path, r->id);
        return -EBADMSG;
    }
    if (sync_file && fsync(fd) != 0) return -errno;
    fprintf(stderr, "okphotos: original %s:%s fetched from its %s root (%lld bytes, SHA-256 checked)\n", r->tier,
            r->stored_path, remote ? "okdisk" : "local", (long long)n);
    return 0;
}

/* Error precedence over the rows tried: offline, then a mismatch, then an I/O error, else
 * missing. */
static int err_rank(int e)
{
    return e == -EHOSTDOWN ? 3 : e == -EBADMSG ? 2 : e == -ENOENT ? 0 : 1;
}

static int worse(int have, int e)
{
    return err_rank(e) > err_rank(have) ? e : have;
}

/* Temporary files a crash left in an entry's directory go once they are MD_TMP_TTL old. */
static void tidy_tmp(int bfd)
{
    int fd = openat(bfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *d = fd >= 0 ? fdopendir(fd) : NULL;
    if (!d) {
        if (fd >= 0) close(fd);
        return;
    }
    time_t now = time(NULL);
    struct dirent *de;
    while ((de = readdir(d))) {
        struct stat st;
        if (strncmp(de->d_name, MD_TMP_PREFIX, strlen(MD_TMP_PREFIX)) == 0 &&
            fstatat(bfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) && st.st_mtime < now - MD_TMP_TTL)
            unlinkat(bfd, de->d_name, 0);
    }
    closedir(d);
}

/* Publishes the verified temp file tmp (in bfd) as name, never replacing a good entry: a fd
 * for reading the published (or already present, same size) entry, or -errno. tfd is the
 * temp's fd (closed here). */
static int publish(int bfd, const char *tmp, int tfd, const char *name, long long size, int bad_present, dev_t bad_dev,
                   ino_t bad_ino)
{
    if (bad_present) { /* an SSD copy of the wrong size: replaced only while it is still that file */
        struct stat st;
        if (fstatat(bfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && st.st_dev == bad_dev && st.st_ino == bad_ino) {
            if (unlinkat(bfd, name, 0) == 0)
                fprintf(stderr, "okphotos: original cache entry %s had the wrong size: replaced\n", name);
        }
    }
    int r = app_rename_noreplace(bfd, tmp, bfd, name);
    if (r != 0 && app_rename_noreplace_unsupported(errno)) {
        /* no RENAME_NOREPLACE here: link (never replaces) then drop the temp name */
        r = linkat(bfd, tmp, bfd, name, 0);
        if (r == 0) unlinkat(bfd, tmp, 0);
    }
    if (r == 0) {
        fsync(bfd);
        tidy_tmp(bfd);
        if (lseek(tfd, 0, SEEK_SET) != 0) {
            close(tfd);
            return -EIO;
        }
        return tfd;
    }
    int e = -errno;
    unlinkat(bfd, tmp, 0);
    if (e == -EEXIST) { /* published meanwhile (the storage engine): the entry, when it is the file */
        int fd = openat(bfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        struct stat st;
        if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (long long)st.st_size == size) {
            int fl = fcntl(fd, F_GETFL);
            if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
            close(tfd);
            return fd;
        }
        if (fd >= 0) close(fd);
        /* not usable: keep reading our verified (now unlinked) copy */
        if (lseek(tfd, 0, SEEK_SET) == 0) return tfd;
    }
    close(tfd);
    return e;
}

int md_open_original_go_ex(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name,
                           md_cancel *cancel)
{
    if (!a || !lower_hex64(sha_hex)) return -ENOENT;
    if (cancel && (md_cancel_requested(cancel) || app_stopping())) return -ECANCELED;
    char ext[17], rel[160], fname[96];
    st_ext_of(name ? name : "", ext);
    md_row *rows = calloc(MD_MAX_ROWS, sizeof *rows);
    if (!rows) return -ENOMEM;
    int n = md_rows(a, sha_hex, tier, stored_path, ext, rows, MD_MAX_ROWS);
    int rc = -ENOENT;
    if (n < 0) {
        rc = -EIO;
        goto out;
    }
    if (n == 0) goto out; /* no row holds this file: nothing is served */
    uint8_t want[32];
    st_unhex(sha_hex, want, 32);

    /* 1. the inbox copy of a row not stored yet */
    for (int i = 0; i < n; i++) {
        const char *cands[2] = {rows[i].inbox, rows[i].inbox2};
        for (int k = 0; k < 2; k++) {
            if (!cands[k][0]) continue;
            int fd = open_sized(a, APP_DIR_INBOX, cands[k], rows[i].size);
            if (fd >= 0) {
                rc = fd;
                goto out;
            }
        }
    }

    /* 2. the SSD copy (3. fetches it when it is missing) */
    snprintf(fname, sizeof fname, "%s.%s", sha_hex, ext);
    snprintf(rel, sizeof rel, "originals/%.2s/%.2s/%s", sha_hex, sha_hex + 2, fname);
    long long size = rows[0].size;
    int fd = open_sized(a, APP_DIR_CACHE, rel, size);
    if (fd >= 0) {
        rc = fd;
        goto out;
    }
    md_flight fl;
    if (flight_begin(&fl, fname, cancel) != 0) {
        rc = -ECANCELED;
        goto out;
    }
    int bad = 0;
    struct stat bst = {0};
    fd = open_sized(a, APP_DIR_CACHE, rel, size); /* fetched by the flight we waited for */
    if (fd >= 0) {
        flight_end(&fl);
        rc = fd;
        goto out;
    }
    if (fd == -ESTALE) {
        int bfd = bucket_open(a, sha_hex, 0);
        if (bfd >= 0 && fstatat(bfd, fname, &bst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(bst.st_mode)) bad = 1;
        if (bfd >= 0) close(bfd);
    }

    /* 3. a tier root that holds it; published as the SSD copy when the cap has room */
    long long cap = originals_cap(a);
    int keep = cap > 0 && size <= cap;
    int bfd = bucket_open(a, sha_hex, keep);
    if (bfd < 0 && keep) keep = 0, bfd = bucket_open(a, sha_hex, 0);
    int dirfd = bfd;
    if (dirfd < 0 && a->cache_dir) dirfd = open(a->cache_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    char tmp[48] = "";
    int tfd = dirfd >= 0 ? private_file(dirfd, keep ? tmp : NULL) : -ENOENT;
    if (tfd < 0) {
        rc = tfd;
        fprintf(stderr, "okphotos: original %.12s: no private file on the cache disk: %s\n", sha_hex, strerror(-tfd));
    } else {
        int got = -ENOENT;
        for (int i = 0; i < n; i++) {
            if (!rows[i].tier[0]) continue;
            int e = fetch_row(a, &rows[i], want, tfd, keep, cancel);
            if (e == 0) {
                got = 0;
                break;
            }
            if (e == -ECANCELED) {
                got = -ECANCELED;
                break;
            }
            got = worse(got, e);
        }
        if (got != 0) {
            if (keep) unlinkat(dirfd, tmp, 0);
            close(tfd);
            rc = got;
            /* an asset waiting in the inbox whose copy is gone: as Go, its root ("working") */
        } else if (keep) {
            rc = publish(dirfd, tmp, tfd, fname, size, bad, bst.st_dev, bst.st_ino);
        } else {
            rc = lseek(tfd, 0, SEEK_SET) == 0 ? tfd : (close(tfd), -EIO);
        }
    }
    if (dirfd >= 0) close(dirfd);
    flight_end(&fl);
    if (rc >= 0 && keep) {
        st_state *st = st_get(a);
        if (st) st_cache_trim_originals(st, cap, fname);
    }
out:
    free(rows);
    return rc;
}

int md_open_original_go(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name)
{
    return md_open_original_go_ex(a, tier, stored_path, sha_hex, name, NULL);
}

int md_open_original_local_go(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name)
{
    if (!a || !lower_hex64(sha_hex)) return -ENOENT;
    char ext[17], rel[160], fname[96];
    st_ext_of(name ? name : "", ext);
    md_row *rows = calloc(MD_MAX_ROWS, sizeof *rows);
    if (!rows) return -ENOMEM;
    int n = md_rows(a, sha_hex, tier, stored_path, ext, rows, MD_MAX_ROWS);
    int rc = -ENOENT;
    if (n <= 0) goto out;
    for (int i = 0; i < n; i++) {
        const char *cands[2] = {rows[i].inbox, rows[i].inbox2};
        for (int k = 0; k < 2; k++) {
            if (!cands[k][0]) continue;
            int fd = open_sized(a, APP_DIR_INBOX, cands[k], rows[i].size);
            if (fd >= 0) {
                rc = fd;
                goto out;
            }
        }
    }
    snprintf(fname, sizeof fname, "%s.%s", sha_hex, ext);
    snprintf(rel, sizeof rel, "originals/%.2s/%.2s/%s", sha_hex, sha_hex + 2, fname);
    int fd = open_sized(a, APP_DIR_CACHE, rel, rows[0].size);
    if (fd >= 0) rc = fd;
out:
    free(rows);
    return rc;
}

int md_original_local_go(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name)
{
    if (!a || !lower_hex64(sha_hex)) return 0;
    char ext[17], rel[160], fname[96];
    st_ext_of(name ? name : "", ext);
    md_row *rows = calloc(MD_MAX_ROWS, sizeof *rows);
    if (!rows) return 0;
    int n = md_rows(a, sha_hex, tier, stored_path, ext, rows, MD_MAX_ROWS);
    int rc = 0;
    if (n <= 0) goto out;
    /* 1. Inbox */
    for (int i = 0; i < n; i++) {
        const char *cands[2] = {rows[i].inbox, rows[i].inbox2};
        for (int k = 0; k < 2; k++) {
            if (!cands[k][0]) continue;
            int fd = open_sized(a, APP_DIR_INBOX, cands[k], rows[i].size);
            if (fd >= 0) {
                close(fd);
                rc = 1;
                goto out;
            }
        }
    }
    /* 2. SSD originals cache */
    snprintf(fname, sizeof fname, "%s.%s", sha_hex, ext);
    snprintf(rel, sizeof rel, "originals/%.2s/%.2s/%s", sha_hex, sha_hex + 2, fname);
    int fd = open_sized(a, APP_DIR_CACHE, rel, rows[0].size);
    if (fd >= 0) {
        close(fd);
        rc = 1;
        goto out;
    }
    /* 3. Tier roots (never contact OKDisk here) */
    if (!a->go) goto out;
    go_file *f = malloc(sizeof *f);
    if (!f) goto out;
    go_store_get(a->go, f);
    for (int i = 0; i < n; i++) {
        int role = go_role_index(rows[i].tier);
        if ((role != GO_WORKING && role != GO_PICKED) || !rows[i].stored_path[0] || !st_rel_ok(rows[i].stored_path, 0))
            continue;
        if (!f->root_set[role]) continue;
        if (strncmp(f->root[role], "okdisk://", 9) == 0) {
            if (go_store_okdisk_allowed(a->go, f->root[role])) rc = 2; /* remote probe needed */
        } else {
            int dfd = app_root_dirfd(a, rows[i].tier);
            if (dfd >= 0) {
                int have = st_stat(dfd, rows[i].stored_path, NULL, NULL) == 0;
                close(dfd);
                if (have) {
                    rc = 1;
                    break;
                }
            }
        }
    }
    free(f);
out:
    free(rows);
    return rc;
}

int md_original_probe_remote_go(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name)
{
    if (!a || !a->go || !lower_hex64(sha_hex)) return 0;
    char ext[17];
    st_ext_of(name ? name : "", ext);
    md_row *rows = calloc(MD_MAX_ROWS, sizeof *rows);
    if (!rows) return 0;
    int n = md_rows(a, sha_hex, tier, stored_path, ext, rows, MD_MAX_ROWS);
    int online = 0;
    for (int i = 0; i < n && !online; i++) {
        int role = go_role_index(rows[i].tier);
        if ((role != GO_WORKING && role != GO_PICKED) || !rows[i].stored_path[0] || !st_rel_ok(rows[i].stored_path, 0))
            continue;
        app_root v;
        if (app_root_get(a, rows[i].tier, &v) == 0 && v.state == APP_ROOT_ONLINE) online = 1;
    }
    free(rows);
    return online;
}
