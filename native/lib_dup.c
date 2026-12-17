/* lib_dup.c - staging, linking and recovery of physical duplicates (see lib_dup.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "lib_dup.h"
#include "plat.h"

#include "lib_util.h"
#include "st_internal.h"
#include "st_fs.h"
#include "st_util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DUP_PREFIX "dup-"
#define JOURNAL "journal"

struct dup_stage {
    app *a;
    int tempfd, dirfd;
    char dir[32]; /* dup-<16 hex> */
    char id[24];  /* d_<16 hex> */
    size_t n;
    char **linked; /* dest of each link made (NULL = none) */
};

#ifdef APP_TEST_HOOKS
/* Crash tests only (the hooks build): OKPHOTOS_DUP_KILL_AT=linked|committed. */
void dup_kill_point(const char *point)
{
    const char *spec = getenv("OKPHOTOS_DUP_KILL_AT");
    if (spec && !strcmp(spec, point)) {
        fprintf(stderr, "library: test kill point duplicate %s\n", point);
        raise(SIGKILL);
    }
}
#endif

static int fsync_dir(int fd)
{
    return fsync(fd) == 0 || errno == EINVAL ? 0 : -errno;
}

/* The scratch directory a->temp_dir (ROOT/temp: the same filesystem as the tier roots, which the
 * links need), opened without following a symlink; never a->root + "temp". fd or -errno. */
static int temp_open(app *a)
{
    if (!a->temp_dir) return -ENOENT;
    int fd = open(a->temp_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    return fd >= 0 ? fd : -errno;
}

int dup_begin(app *a, size_t n, dup_stage **out)
{
    *out = NULL;
    dup_stage *s = calloc(1, sizeof *s);
    if (!s || !(s->linked = calloc(n ? n : 1, sizeof *s->linked))) {
        if (s) free(s);
        return -ENOMEM;
    }
    s->a = a;
    s->n = n;
    s->dirfd = -1;
    s->tempfd = temp_open(a);
    if (s->tempfd < 0) {
        int e = s->tempfd;
        free(s->linked);
        free(s);
        return e;
    }
    unsigned char rnd[8];
    char hex[17];
    for (int tries = 0; tries < 8; tries++) {
        if (lib_random(rnd, sizeof rnd) != 0) break;
        lib_hex(rnd, sizeof rnd, hex);
        snprintf(s->dir, sizeof s->dir, DUP_PREFIX "%s", hex);
        snprintf(s->id, sizeof s->id, "d_%s", hex);
        if (mkdirat(s->tempfd, s->dir, 0700) == 0) {
            s->dirfd = openat(s->tempfd, s->dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            break;
        }
        if (errno != EEXIST) break;
    }
    if (s->dirfd < 0) {
        int e = errno ? -errno : -EIO;
        if (s->dir[0]) unlinkat(s->tempfd, s->dir, AT_REMOVEDIR);
        close(s->tempfd);
        free(s->linked);
        free(s);
        return e;
    }
    fsync_dir(s->tempfd);
    *out = s;
    return 0;
}

const char *dup_id(const dup_stage *s) { return s->id; }

/* Copies src (from its current offset) to dst while hashing, checks the length and SHA-256 and
 * fsyncs dst. 0, DUP_E_INTEGRITY, or a negative errno. Closes neither fd. */
static int copy_verified(int src, int dst, int64_t size, const unsigned char sha[32])
{
    st_sha256 h;
    st_sha256_init(&h);
    static __thread char buf[1 << 16];
    int64_t total = 0;
    int err = 0;
    for (;;) {
        ssize_t k = read(src, buf, sizeof buf);
        if (k < 0) {
            if (errno == EINTR) continue;
            err = -errno;
            break;
        }
        if (k == 0) break;
        st_sha256_update(&h, buf, (size_t)k);
        total += k;
        for (ssize_t off = 0; off < k;) {
            ssize_t w = write(dst, buf + off, (size_t)(k - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                err = -errno;
                break;
            }
            off += w;
        }
        if (err) break;
    }
    uint8_t got[32];
    st_sha256_final(&h, got);
    if (!err && (total != size || memcmp(got, sha, 32) != 0)) err = DUP_E_INTEGRITY;
    if (!err && fsync(dst) != 0) err = -errno;
    return err;
}

int dup_copy(dup_stage *s, size_t i, const char *tier, const char *stored_path, const char *file_sha_hex,
             const char *name, int64_t size, const unsigned char sha[32])
{
    int src = app_open_original(s->a, tier, stored_path, file_sha_hex, name);
    if (src < 0) return src;
    char part[32];
    snprintf(part, sizeof part, "%zu.part", i);
    int dst = openat(s->dirfd, part, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (dst < 0) {
        int e = -errno;
        close(src);
        return e;
    }
    int err = copy_verified(src, dst, size, sha);
    close(src);
    if (close(dst) != 0 && !err) err = -errno;
    if (err) unlinkat(s->dirfd, part, 0);
    return err;
}

/* ---- the Go layout: STATE/inbox/d_<16 hex>/<sha>.<ext> (storageapi DuplicateAssets) ---------- */

#define GO_DUP_PART ".dup-"

int dup_go_storage_ready(app *a)
{
    st_state *st = st_get(a);
    if (!st) return 0;
    pthread_mutex_lock(&st->mu);
    int ok = st->unusable[0] == '\0';
    pthread_mutex_unlock(&st->mu);
    return ok;
}

/* d_<16 lowercase hex> */
static int go_dup_dir_name(const char *n)
{
    if (strncmp(n, "d_", 2) != 0 || strlen(n) != 18) return 0;
    for (int i = 2; i < 18; i++)
        if (!((n[i] >= '0' && n[i] <= '9') || (n[i] >= 'a' && n[i] <= 'f'))) return 0;
    return 1;
}

/* Removes the entries a duplicate staging directory may hold (<64 hex>.<ext> and .dup-*.part),
 * then the directory when it is empty. 0 when it is gone. */
static int go_dup_remove(int inboxfd, const char *id)
{
    int fd = openat(inboxfd, id, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 0 : -errno;
    int d2 = dup(fd);
    DIR *d = d2 >= 0 ? fdopendir(d2) : NULL;
    struct dirent *e;
    while (d && (e = readdir(d))) {
        const char *nm = e->d_name;
        if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
        int ours = !strncmp(nm, GO_DUP_PART, strlen(GO_DUP_PART)) || (strlen(nm) > 65 && nm[64] == '.');
        struct stat st;
        if (ours && fstatat(fd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode)) unlinkat(fd, nm, 0);
    }
    if (d) closedir(d);
    else if (d2 >= 0) close(d2);
    fsync_dir(fd);
    close(fd);
    int r = unlinkat(inboxfd, id, AT_REMOVEDIR) == 0 ? 0 : -errno;
    fsync_dir(inboxfd);
    return r;
}

int dup_go_stage(app *a, const char *tier, const char *stored_path, const char *file_sha_hex, const char *file_name,
                 int64_t size, const unsigned char sha[32], char id[24], char *rel, size_t relcap)
{
    id[0] = '\0';
    char ext[17];
    st_ext_of(file_name ? file_name : "", ext);
    int inboxfd = app_open_in(a, APP_DIR_INBOX, "", 'd');
    if (inboxfd < 0) return inboxfd;
    int dirfd = -1, err = 0;
    for (int tries = 0; tries < 8 && dirfd < 0; tries++) {
        unsigned char rnd[8];
        char hex[17];
        if (lib_random(rnd, sizeof rnd) != 0) {
            err = -EIO;
            break;
        }
        lib_hex(rnd, sizeof rnd, hex);
        snprintf(id, 24, "d_%s", hex);
        if (mkdirat(inboxfd, id, 0700) == 0) {
            dirfd = openat(inboxfd, id, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (dirfd < 0) err = -errno;
            break;
        }
        if (errno != EEXIST) {
            err = -errno;
            break;
        }
    }
    if (dirfd < 0) {
        if (!err) err = -EEXIST;
        if (id[0]) unlinkat(inboxfd, id, AT_REMOVEDIR);
        id[0] = '\0';
        close(inboxfd);
        return err;
    }
    char final[96], part[48], hex[17];
    snprintf(final, sizeof final, "%s.%s", file_sha_hex, ext);
    unsigned char rnd[8];
    lib_random(rnd, sizeof rnd);
    lib_hex(rnd, sizeof rnd, hex);
    snprintf(part, sizeof part, GO_DUP_PART "%s.part", hex);
    int src = app_open_original(a, tier, stored_path, file_sha_hex, file_name);
    if (src < 0) err = src;
    int dst = -1;
    if (!err) {
        dst = openat(dirfd, part, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (dst < 0) err = -errno;
    }
    if (!err) err = copy_verified(src, dst, size, sha);
    if (src >= 0) close(src);
    if (dst >= 0 && close(dst) != 0 && !err) err = -errno;
    if (!err && app_rename_noreplace(dirfd, part, dirfd, final) != 0) err = -errno;
    if (!err) err = fsync_dir(dirfd);
    if (!err) err = fsync_dir(inboxfd);
    close(dirfd);
    if (err) {
        go_dup_remove(inboxfd, id);
        id[0] = '\0';
    } else if (snprintf(rel, relcap, "%s/%s", id, final) >= (int)relcap) {
        go_dup_remove(inboxfd, id);
        id[0] = '\0';
        err = -ENAMETOOLONG;
    }
    close(inboxfd);
    return err;
}

int dup_go_queue_store_locked(app *a, int64_t asset_id, const char *rel)
{
    if (storage_queue_store_locked(a, asset_id) != 0) return -1;
    /* StoreInbox takes the staged name (the source's file name), which may differ from the one
     * storage derives from the duplicate's name: keep the staged one, as the import does. */
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(a->db, "UPDATE ops SET src = ?1 WHERE asset_id = ?2 AND kind = 'store' AND state = 'queued'"
                                  " AND src_root = 'inbox' AND src <> ?1", -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, rel, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, asset_id);
    int rc = sqlite3_step(st) == SQLITE_DONE ? 0 : -1;
    sqlite3_finalize(st);
    if (rc) return -1;
    long long n = -1;
    if (sqlite3_prepare_v2(a->db, "SELECT count(*) FROM ops WHERE asset_id = ? AND kind = 'store' AND state = 'queued'"
                                  " AND src_root = 'inbox'", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, asset_id);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return n == 1 ? 0 : -1;
}

void dup_go_unstage(app *a, const char *id)
{
    if (!id || !go_dup_dir_name(id)) return;
    int inboxfd = app_open_in(a, APP_DIR_INBOX, "", 'd');
    if (inboxfd < 0) return;
    go_dup_remove(inboxfd, id);
    close(inboxfd);
}

/* A start after a crash: staging directories whose rows never committed go (their import_id is
 * on no asset); committed ones stay for the storage engine (its recovery queues their stores),
 * only a leftover .dup-*.part is dropped from them. */
static void go_recover(app *a)
{
    int inboxfd = app_open_in(a, APP_DIR_INBOX, "", 'd');
    if (inboxfd < 0) return;
    int d2 = dup(inboxfd);
    DIR *d = d2 >= 0 ? fdopendir(d2) : NULL;
    struct dirent *e;
    int removed = 0, kept = 0;
    while (d && (e = readdir(d))) {
        if (!go_dup_dir_name(e->d_name)) continue;
        int used = -1;
        pthread_mutex_lock(&a->mu);
        sqlite3_stmt *st = NULL;
        if (a->db && sqlite3_prepare_v2(a->db, "SELECT EXISTS (SELECT 1 FROM assets WHERE import_id = ?)", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, e->d_name, -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) == SQLITE_ROW) used = sqlite3_column_int(st, 0);
        }
        sqlite3_finalize(st);
        pthread_mutex_unlock(&a->mu);
        if (used == 0) {
            if (go_dup_remove(inboxfd, e->d_name) == 0) removed++;
            continue;
        }
        if (used == 1) {
            kept++;
            int fd = openat(inboxfd, e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            int d3 = fd >= 0 ? dup(fd) : -1;
            DIR *dd = d3 >= 0 ? fdopendir(d3) : NULL;
            struct dirent *f;
            while (dd && (f = readdir(dd)))
                if (!strncmp(f->d_name, GO_DUP_PART, strlen(GO_DUP_PART))) unlinkat(fd, f->d_name, 0);
            if (dd) closedir(dd);
            else if (d3 >= 0) close(d3);
            if (fd >= 0) close(fd);
        }
    }
    if (d) closedir(d);
    else if (d2 >= 0) close(d2);
    close(inboxfd);
    if (removed)
        fprintf(stderr, "library: duplicate staging: %d uncommitted inbox director%s removed, %d committed kept\n", removed,
                removed == 1 ? "y" : "ies", kept);
}

int dup_tier_root(app *a, const char *tier)
{
    char rel[4096];
    int r = app_tier_rel(a, tier, rel, sizeof rel);
    if (r == 1) return -ENOENT;
    if (r != 0) return -EINVAL;
    int fd = app_open_beneath(a->root, rel, 'd');
    if (fd < 0) return fd == -ENOENT ? -EIO : fd; /* a configured root that is not there: offline */
    if (st_marker_check(fd, a->library_id, tier, NULL) != 0) {
        close(fd);
        return -EIO;
    }
    return fd;
}

int dup_journal(dup_stage *s, const char *const *dest, const char *const *rend_hex)
{
    jbuf b = {0};
    for (size_t i = 0; i < s->n; i++) {
        size_t dn = strlen(dest[i]);
        char *hx = malloc(dn * 2 + 1);
        if (!hx) {
            jb_free(&b);
            return -ENOMEM;
        }
        lib_hex((const unsigned char *)dest[i], dn, hx);
        jb_printf(&b, "%s %zu %s\n", rend_hex[i], i, hx);
        free(hx);
    }
    if (b.err) {
        jb_free(&b);
        return -ENOMEM;
    }
    int fd = openat(s->dirfd, JOURNAL ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    int err = fd < 0 ? -errno : 0;
    for (size_t off = 0; !err && off < b.n;) {
        ssize_t w = write(fd, b.p + off, b.n - off);
        if (w < 0 && errno != EINTR) err = -errno;
        if (w > 0) off += (size_t)w;
    }
    if (!err && fsync(fd) != 0) err = -errno;
    if (fd >= 0) close(fd);
    jb_free(&b);
    if (!err && renameat(s->dirfd, JOURNAL ".tmp", s->dirfd, JOURNAL) != 0) err = -errno;
    if (!err) err = fsync_dir(s->dirfd);
    return err;
}

/* Opens the parent of rel below rootfd (created when create), and gives the last component. */
static int open_parent(int rootfd, const char *rel, int create, const char **base)
{
    const char *sl = strrchr(rel, '/');
    if (!sl) {
        *base = rel;
        int fd = openat(rootfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        return fd < 0 ? -errno : fd;
    }
    char dir[4096];
    size_t k = (size_t)(sl - rel);
    if (k >= sizeof dir) return -ENAMETOOLONG;
    memcpy(dir, rel, k);
    dir[k] = 0;
    *base = sl + 1;
    if (create) {
        int r = st_mkdirall(rootfd, dir);
        if (r) return r;
    }
    return st_open_dir(rootfd, dir);
}

int dup_link(dup_stage *s, int rootfd, size_t i, const char *dest)
{
    if (!st_rel_ok(dest, 0)) return ST_E_BADPATH;
    const char *base;
    int pfd = open_parent(rootfd, dest, 1, &base);
    if (pfd < 0) return pfd;
    char part[32];
    snprintf(part, sizeof part, "%zu.part", i);
    int r = linkat(s->dirfd, part, pfd, base, 0) == 0 ? 0 : -errno;
    close(pfd);
    if (r == 0 && !(s->linked[i] = strdup(dest))) {
        /* cannot remember it: undo now */
        int p2 = open_parent(rootfd, dest, 0, &base);
        if (p2 >= 0) unlinkat(p2, base, 0), close(p2);
        return -ENOMEM;
    }
    return r;
}

int dup_sync(dup_stage *s, int rootfd)
{
    for (size_t i = 0; i < s->n; i++) {
        if (!s->linked[i]) continue;
        const char *base;
        int pfd = open_parent(rootfd, s->linked[i], 0, &base);
        if (pfd < 0) return pfd;
        int r = fsync_dir(pfd);
        close(pfd);
        if (r) return r;
    }
    return 0;
}

/* Unlinks dest below rootfd only while it is the same inode as part (in dirfd). */
static void unlink_if_ours(int dirfd, const char *part, int rootfd, const char *dest)
{
    struct stat ps, ds;
    if (!st_rel_ok(dest, 0) || fstatat(dirfd, part, &ps, AT_SYMLINK_NOFOLLOW) != 0) return;
    const char *base;
    int pfd = open_parent(rootfd, dest, 0, &base);
    if (pfd < 0) return;
    if (fstatat(pfd, base, &ds, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(ds.st_mode) && ds.st_dev == ps.st_dev &&
        ds.st_ino == ps.st_ino) {
        if (unlinkat(pfd, base, 0) == 0) fsync_dir(pfd);
    }
    close(pfd);
}

void dup_unlink_all(dup_stage *s, int rootfd)
{
    for (size_t i = 0; i < s->n; i++) {
        if (!s->linked[i]) continue;
        char part[32];
        snprintf(part, sizeof part, "%zu.part", i);
        unlink_if_ours(s->dirfd, part, rootfd, s->linked[i]);
        free(s->linked[i]);
        s->linked[i] = NULL;
    }
}

/* Removes every entry of a staging directory, then the directory. */
static void remove_stage(int tempfd, const char *name)
{
    int fd = openat(tempfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0) {
        int d2 = dup(fd);
        DIR *d = d2 >= 0 ? fdopendir(d2) : NULL;
        struct dirent *e;
        while (d && (e = readdir(d)))
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) unlinkat(fd, e->d_name, 0);
        if (d) closedir(d);
        else if (d2 >= 0) close(d2);
        close(fd);
    }
    unlinkat(tempfd, name, AT_REMOVEDIR);
    fsync_dir(tempfd);
}

void dup_end(dup_stage *s)
{
    if (!s) return;
    for (size_t i = 0; i < s->n; i++) free(s->linked[i]);
    free(s->linked);
    if (s->dirfd >= 0) close(s->dirfd);
    remove_stage(s->tempfd, s->dir);
    close(s->tempfd);
    free(s);
}

/* ---- recovery ------------------------------------------------------------------------------ */

static int committed_locked(sqlite3 *db, const char *rend_hex)
{
    unsigned char sum[32];
    if (strlen(rend_hex) != 64 || lib_unhex(rend_hex, 64, sum) != 0) return -1;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM assets WHERE sha256 = ?", -1, &st, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_blob(st, 1, sum, 32, SQLITE_STATIC);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
}

static void recover_one(app *a, int tempfd, const char *name, int rootfd)
{
    int dfd = openat(tempfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) return;
    char *buf = NULL;
    int jfd = openat(dfd, JOURNAL, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat jst;
    if (jfd >= 0 && fstat(jfd, &jst) == 0 && S_ISREG(jst.st_mode) && jst.st_size < (64 << 20) &&
        (buf = malloc((size_t)jst.st_size + 1))) {
        ssize_t k = pread(jfd, buf, (size_t)jst.st_size, 0);
        if (k != jst.st_size) {
            free(buf);
            buf = NULL;
        } else {
            buf[k] = 0;
        }
    }
    if (jfd >= 0) close(jfd);
    int keep_dir = 0, removed = 0, kept = 0;
    if (buf) {
        if (rootfd < 0) {
            keep_dir = 1; /* the links cannot be judged now: next start */
        } else {
            pthread_mutex_lock(&a->tier_mu);
            pthread_mutex_lock(&a->mu);
            char *save = NULL;
            for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
                char rend[65] = {0}, hx[8200];
                size_t idx;
                if (sscanf(line, "%64s %zu %8199s", rend, &idx, hx) != 3) continue;
                size_t hn = strlen(hx);
                char dest[4100];
                if (hn % 2 || hn / 2 >= sizeof dest || lib_unhex(hx, hn, (unsigned char *)dest) != 0) continue;
                dest[hn / 2] = 0;
                int c = a->db ? committed_locked(a->db, rend) : -1;
                if (c < 0) {
                    keep_dir = 1;
                    continue;
                }
                if (c == 1) {
                    kept++;
                    continue;
                }
                char part[32];
                snprintf(part, sizeof part, "%zu.part", idx);
                unlink_if_ours(dfd, part, rootfd, dest);
                removed++;
            }
            pthread_mutex_unlock(&a->mu);
            pthread_mutex_unlock(&a->tier_mu);
        }
        free(buf);
    }
    close(dfd);
    if (!keep_dir) remove_stage(tempfd, name);
    fprintf(stderr, "library: duplicate staging %s %s (%d committed kept, %d uncommitted rolled back)\n", name,
            keep_dir ? "kept for a later start" : "recovered", kept, removed);
}

void dup_recover(app *a)
{
    if (a->layout == APP_LAYOUT_GO) {
        go_recover(a);
        return;
    }
    int tempfd = temp_open(a);
    if (tempfd < 0) return;
    int d2 = dup(tempfd);
    DIR *d = d2 >= 0 ? fdopendir(d2) : NULL;
    char **names = NULL;
    size_t n = 0, cap = 0;
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (strncmp(e->d_name, DUP_PREFIX, strlen(DUP_PREFIX)) != 0) continue;
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 8;
            char **nn = realloc(names, nc * sizeof *nn);
            if (!nn) break;
            names = nn, cap = nc;
        }
        if (!(names[n] = strdup(e->d_name))) break;
        n++;
    }
    if (d) closedir(d);
    else if (d2 >= 0) close(d2);
    if (n) {
        int rootfd = dup_tier_root(a, "working");
        for (size_t i = 0; i < n; i++) recover_one(a, tempfd, names[i], rootfd);
        if (rootfd >= 0) close(rootfd);
    }
    for (size_t i = 0; i < n; i++) free(names[i]);
    free(names);
    close(tempfd);
}
