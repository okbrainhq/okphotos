/* go_migrate.c - shared catalog migration logic and safe upgrade of existing Go okphotosd
 * catalogs (go_layout.h, internal/catalog/migrate.go).
 *
 * This is the single translation unit that embeds internal/catalog/migrations (via the
 * build-generated migrations.h, with each file's SHA-256). Both native --root (catalog_open)
 * and --state / staged snapshot upgrades (go_catalog_upgrade / go_catalog_upgrade_staged) run
 * go_catalog_migrate_db() over the exact embedded SQL without forking it.
 *
 * Upgrade strategy (under STATE/lock):
 *   1. Validate file/directory ownership, refuse unknown/interrupted artifacts (.pre-upgrade,
 *      .pre-upgrade.tmp, -journal), inspect the 100-byte SQLite WAL header, and clean only
 *      verified owned abandoned scratch directories first (suspicious entries fail closed).
 *   2. Handle active WAL without full-size scratch copies:
 *      - When no non-empty -wal exists, open ?immutable=1 (zero writes, zero copies) to inspect
 *        schema_migrations, user_version, and settings.library_id without duplicating
 *        go_catalog_open()'s PRAGMA quick_check(1).
 *      - When a non-empty -wal exists (live upgrade only; staged upgrades refuse -wal/-shm),
 *        never treat ?immutable=1 as definitive and never copy the main DB. Stream-verify only
 *        the -wal header and committed frames (SQLite WAL checksums) to determine effective
 *        user_version/WAL mode: reject future/older/uninitialized/corrupt WAL states untouched,
 *        and return 0 for current-schema DBs (including first-open crashes and mid-checkpoint
 *        WALs) so go_catalog_open() performs full WAL recovery and schema/quick_check validation.
 *   3. Older valid standalone catalogs (no -wal/-shm, writable, passing integrity_check,
 *      foreign_key_check, structure, live-work checks, and pre-upgrade key row-count snapshot)
 *      are copied into a fresh private 0700 scratch directory, upgraded via
 *      go_catalog_migrate_db(), post-verified (schema, integrity_check, foreign_key_check,
 *      library_id, key row counts before/after, and expected migration transforms),
 *      WAL-checkpointed (TRUNCATE), closed, checked WAL-free, chmod'd, and fsynced.
 *   4. For live upgrades (go_catalog_upgrade), preserve an independent, private (0600), durable
 *      pre-upgrade rollback copy (<base>.replaced-v<cur>-<stamp>[-<k>]) via renameat2
 *      RENAME_NOREPLACE + fsync(dirfd) without ever clobbering unexpected files or creating
 *      hard links to the live catalog. Staged snapshot upgrades (go_catalog_upgrade_staged)
 *      omit rollback copies so restore workspaces never accumulate them. After rechecking the
 *      original file's identity, metadata, and absence of sidecars, the verified upgraded copy
 *      is atomically installed with renameat() + fsync(dirfd).
 */
#include "go_layout.h"
#include "plat.h"
#include "migrations.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef SQLITE_OPEN_NOFOLLOW
#define SQLITE_OPEN_NOFOLLOW 0
#endif

#ifdef APP_TEST_HOOKS
static void mig_crash_at(const char *stage)
{
    const char *s = getenv("OKPHOTOS_MIGRATE_CRASH_AT");
    if (s && strcmp(s, stage) == 0) _exit(77);
}

static int mig_fail_at(int version)
{
    const char *s = getenv("OKPHOTOS_MIGRATE_FAIL_AT");
    return s && *s && atoi(s) == version;
}

static int mig_drop_row(void)
{
    const char *s = getenv("OKPHOTOS_MIGRATE_DROP_ROW");
    return s && strcmp(s, "1") == 0;
}
#else
#define mig_crash_at(stage) ((void)0)
#define mig_fail_at(version) (0)
#define mig_drop_row() (0)
#endif

static void set_err(char *err, size_t errcap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_err(char *err, size_t errcap, const char *fmt, ...)
{
    if (!err || errcap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errcap, fmt, ap);
    va_end(ap);
}

static int is_corrupt_rc(sqlite3 *db)
{
    int c = sqlite3_errcode(db) & 0xff;
    return c == SQLITE_CORRUPT || c == SQLITE_NOTADB;
}

static void set_db_err(sqlite3 *db, const char *label, char *err, size_t errcap)
{
    if (is_corrupt_rc(db))
        set_err(err, errcap, "%s is damaged (%s); refusing", label, sqlite3_errmsg(db));
    else
        set_err(err, errcap, "%s: %s", label, sqlite3_errmsg(db));
}

static void fmt_utc(time_t t, char out[21])
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 21, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static void fmt_stamp_utc(time_t t, char out[17])
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 17, "%Y%m%dT%H%M%SZ", &tm);
}

static int is_hex32(const char *s)
{
    if (!s) return 0;
    for (int i = 0; i < 32; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return s[32] == '\0';
}

static int exec_sql(sqlite3 *db, const char *sql, char *err, size_t errcap)
{
    char *msg = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &msg) == SQLITE_OK) return 0;
    set_err(err, errcap, "%s", msg ? msg : sqlite3_errmsg(db));
    sqlite3_free(msg);
    return -1;
}

static int query_int64(sqlite3 *db, const char *sql, const char *p1, long long *out, int *isnull)
{
    sqlite3_stmt *st = NULL;
    int rc = -1;
    if (isnull) *isnull = 1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    if (p1 && sqlite3_bind_text(st, 1, p1, -1, SQLITE_STATIC) != SQLITE_OK) goto done;
    int s = sqlite3_step(st);
    if (s == SQLITE_ROW) {
        if (sqlite3_column_type(st, 0) == SQLITE_NULL) {
            if (isnull) *isnull = 1;
            *out = 0;
            rc = 0;
        } else if (sqlite3_column_type(st, 0) == SQLITE_INTEGER) {
            if (isnull) *isnull = 0;
            *out = sqlite3_column_int64(st, 0);
            rc = 0;
        }
    } else if (s == SQLITE_DONE) {
        if (isnull) *isnull = 1;
        *out = 0;
        rc = 0;
    }
done:
    sqlite3_finalize(st);
    return rc;
}

static int query_text(sqlite3 *db, const char *sql, const char *p1, char *out, size_t cap, int *isnull)
{
    sqlite3_stmt *st = NULL;
    int rc = -1;
    if (out && cap) out[0] = '\0';
    if (isnull) *isnull = 1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    if (p1 && sqlite3_bind_text(st, 1, p1, -1, SQLITE_STATIC) != SQLITE_OK) goto done;
    int s = sqlite3_step(st);
    if (s == SQLITE_ROW) {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        if (isnull) *isnull = (t == NULL);
        if (snprintf(out, cap, "%s", t ? t : "") < (int)cap) rc = 0;
    } else if (s == SQLITE_DONE) {
        if (isnull) *isnull = 1;
        rc = 0;
    }
done:
    sqlite3_finalize(st);
    return rc;
}

static int table_exists(sqlite3 *db, const char *name)
{
    long long n = 0;
    int isnull = 1;
    if (query_int64(db, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = ?1", name, &n, &isnull) != 0)
        return -1;
    return !isnull && n > 0 ? 1 : 0;
}

static int column_exists(sqlite3 *db, const char *table, const char *col)
{
    char sql[128];
    if (snprintf(sql, sizeof sql, "SELECT count(*) FROM pragma_table_xinfo('%s') WHERE name = ?1", table) >= (int)sizeof sql)
        return -1;
    long long n = 0;
    int isnull = 1;
    if (query_int64(db, sql, col, &n, &isnull) != 0) return -1;
    return !isnull && n > 0 ? 1 : 0;
}

/* ---- filesystem & scratch helpers ---------------------------------------------------------- */

static int split_path(const char *path, char dir[PATH_MAX], char base[NAME_MAX + 1])
{
    size_t len = strlen(path);
    if (len == 0 || path[len - 1] == '/') return -1;
    const char *slash = strrchr(path, '/');
    const char *bn;
    if (!slash) {
        snprintf(dir, PATH_MAX, ".");
        bn = path;
    } else {
        size_t dn = slash == path ? 1 : (size_t)(slash - path);
        if (dn >= PATH_MAX) return -1;
        memcpy(dir, path, dn);
        dir[dn] = '\0';
        bn = slash + 1;
    }
    size_t bl = strlen(bn);
    if (bl == 0 || bl + 48 >= NAME_MAX || strcmp(bn, ".") == 0 || strcmp(bn, "..") == 0) return -1;
    if (strlen(dir) + 1 + bl + 64 >= PATH_MAX) return -1;
    memcpy(base, bn, bl + 1);
    return 0;
}

/* Exists check via fstatat(..., AT_SYMLINK_NOFOLLOW): 1 exists (fills *out), 0 ENOENT, -1 error. */
static int stat_at_nofollow(int dirfd, const char *name, struct stat *out)
{
    struct stat tmp;
    if (fstatat(dirfd, name, &tmp, AT_SYMLINK_NOFOLLOW) == 0) {
        if (out) *out = tmp;
        return 1;
    }
    return errno == ENOENT ? 0 : -1;
}

static int check_own_reg(const struct stat *st)
{
    return S_ISREG(st->st_mode) && st->st_uid == geteuid() && (st->st_mode & 022) == 0;
}

static int same_file_meta(const struct stat *a, const struct stat *b)
{
    return S_ISREG(a->st_mode) && S_ISREG(b->st_mode) && a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
           a->st_uid == b->st_uid && a->st_mode == b->st_mode && a->st_size == b->st_size &&
           APP_STAT_MTIM(*a).tv_sec == APP_STAT_MTIM(*b).tv_sec && APP_STAT_MTIM(*a).tv_nsec == APP_STAT_MTIM(*b).tv_nsec &&
           APP_STAT_CTIM(*a).tv_sec == APP_STAT_CTIM(*b).tv_sec && APP_STAT_CTIM(*a).tv_nsec == APP_STAT_CTIM(*b).tv_nsec;
}

static uint32_t read_be32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t read_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wal_cksum(const unsigned char *buf, size_t n, int big_endian, uint32_t *s0, uint32_t *s1)
{
    uint32_t a = *s0, b = *s1;
    for (size_t i = 0; i + 8 <= n; i += 8) {
        uint32_t x0 = big_endian ? read_be32(buf + i) : read_le32(buf + i);
        uint32_t x1 = big_endian ? read_be32(buf + i + 4) : read_le32(buf + i + 4);
        a += x0 + b;
        b += x1 + a;
    }
    *s0 = a;
    *s1 = b;
}

/* Read exactly n bytes from fd. Returns 1 on full read, 0 on clean EOF at offset 0, -2 on short
 * read, -1 on I/O error. */
static int read_full(int fd, unsigned char *buf, size_t n)
{
    size_t off = 0;
    while (off < n) {
        ssize_t r = read(fd, buf + off, n - off);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -1;
        if (r == 0) return off == 0 ? 0 : -2;
        off += (size_t)r;
    }
    return 1;
}

static int check_sqlite_wal_header_fd(int fd, const struct stat *want_st, const char *label, uint32_t *pgsz_out,
                                      uint32_t *uv_out, char *err, size_t errcap)
{
    struct stat fst;
    if (fstat(fd, &fst) != 0) {
        set_err(err, errcap, "%s: %s", label, strerror(errno));
        return -1;
    }
    if (want_st && !same_file_meta(want_st, &fst)) {
        set_err(err, errcap, "%s: file changed during inspection; refusing", label);
        return -1;
    }
    unsigned char hdr[100];
    ssize_t hn;
    do {
        hn = pread(fd, hdr, sizeof hdr, 0);
    } while (hn < 0 && errno == EINTR);
    if (hn != (ssize_t)sizeof hdr || memcmp(hdr, "SQLite format 3", 16) != 0) {
        set_err(err, errcap, "%s is not an SQLite database", label);
        return -1;
    }
    uint32_t raw_pgsz = ((uint32_t)hdr[16] << 8) | (uint32_t)hdr[17];
    uint32_t pgsz = (raw_pgsz == 1u) ? 65536u : raw_pgsz;
    if (pgsz < 512u || pgsz > 65536u || (pgsz & (pgsz - 1u)) != 0u) {
        set_err(err, errcap, "%s has an invalid SQLite page size (%u); refusing", label, pgsz);
        return -1;
    }
    if (hdr[18] != 2 || hdr[19] != 2) {
        set_err(err, errcap, "%s is not in WAL mode (okphotosd always leaves it so); refusing to change it", label);
        return -1;
    }
    if (pgsz_out) *pgsz_out = pgsz;
    if (uv_out) *uv_out = read_be32(hdr + 60);
    return 0;
}

/* Copy src_name (in src_dirfd, verified against want_st before and after read) to a newly
 * created 0600 file dst_name in dst_dirfd. */
static int copy_file_at(int src_dirfd, const char *src_name, const struct stat *want_st, int dst_dirfd, const char *dst_name,
                        int do_fsync, const char *label, char *err, size_t errcap)
{
    int sfd = openat(src_dirfd, src_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (sfd < 0) {
        set_err(err, errcap, "%s: cannot open for copy: %s", label, strerror(errno));
        return -1;
    }
    struct stat st1;
    if (fstat(sfd, &st1) != 0 || !same_file_meta(want_st, &st1)) {
        set_err(err, errcap, "%s: file changed before copy; refusing", label);
        close(sfd);
        return -1;
    }
    int dfd = openat(dst_dirfd, dst_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (dfd < 0) {
        set_err(err, errcap, "%s: cannot create scratch copy %s: %s", label, dst_name, strerror(errno));
        close(sfd);
        return -1;
    }
    unsigned char buf[65536];
    off_t copied = 0;
    for (;;) {
        ssize_t n = read(sfd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            set_err(err, errcap, "%s: reading for scratch copy: %s", label, strerror(errno));
            goto fail;
        }
        if (n == 0) break;
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t w = write(dfd, buf + off, (size_t)n - off);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) {
                set_err(err, errcap, "%s: writing scratch copy %s: %s", label, dst_name, strerror(w < 0 ? errno : EIO));
                goto fail;
            }
            off += (size_t)w;
        }
        copied += n;
    }
    struct stat st2;
    if (copied != want_st->st_size || fstat(sfd, &st2) != 0 || !same_file_meta(want_st, &st2)) {
        set_err(err, errcap, "%s: file changed during copy; refusing", label);
        goto fail;
    }
    if (do_fsync && fsync(dfd) != 0) {
        set_err(err, errcap, "%s: fsync scratch copy %s: %s", label, dst_name, strerror(errno));
        goto fail;
    }
    if (close(dfd) != 0) {
        dfd = -1;
        set_err(err, errcap, "%s: closing scratch copy %s: %s", label, dst_name, strerror(errno));
        goto fail;
    }
    dfd = -1;
    close(sfd);
    return 0;
fail:
    if (dfd >= 0) close(dfd);
    if (sfd >= 0) close(sfd);
    (void)unlinkat(dst_dirfd, dst_name, 0);
    return -1;
}

static const char *const k_known_scratch_files[] = {
    "upgrade.db", "upgrade.db-wal", "upgrade.db-shm", "upgrade.db-journal",
    "rollback.db",
    "inspect.db", "inspect.db-wal", "inspect.db-shm", "inspect.db-journal",
};

static int is_known_scratch_file(const char *name)
{
    for (size_t i = 0; i < sizeof k_known_scratch_files / sizeof k_known_scratch_files[0]; i++)
        if (strcmp(name, k_known_scratch_files[i]) == 0) return 1;
    return 0;
}

/* Strictly verify a private 0700 scratch directory contains only our known private regular
 * scratch files, then remove all of them and rmdir it. Fails closed without deleting anything
 * if any unexpected entry, symlink, owner, or permission is seen. */
static int remove_scratch_dir(int dirfd, const char *scratch_name, int *sfd_inout, const char *label, char *err, size_t errcap)
{
    struct stat dst;
    int ex = stat_at_nofollow(dirfd, scratch_name, &dst);
    if (ex < 0) {
        set_err(err, errcap, "%s: cannot inspect scratch entry %s: %s", label, scratch_name, strerror(errno));
        return -1;
    }
    if (ex == 0) return 0;
    if (!S_ISDIR(dst.st_mode) || dst.st_uid != geteuid() || (dst.st_mode & 0777) != 0700) {
        set_err(err, errcap, "%s: unexpected upgrade scratch entry %s (not a private 0700 directory); refusing", label,
                scratch_name);
        return -1;
    }
    int fd = openat(dirfd, scratch_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        set_err(err, errcap, "%s: cannot open scratch directory %s: %s", label, scratch_name, strerror(errno));
        return -1;
    }
    struct stat fst;
    if (fstat(fd, &fst) != 0 || fst.st_dev != dst.st_dev || fst.st_ino != dst.st_ino || !S_ISDIR(fst.st_mode) ||
        fst.st_uid != geteuid() || (fst.st_mode & 0777) != 0700) {
        set_err(err, errcap, "%s: scratch directory %s changed during inspection; refusing", label, scratch_name);
        close(fd);
        return -1;
    }
    int scanfd = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scanfd < 0) {
        set_err(err, errcap, "%s: cannot scan scratch directory %s: %s", label, scratch_name, strerror(errno));
        close(fd);
        return -1;
    }
    DIR *dp = fdopendir(scanfd);
    if (!dp) {
        set_err(err, errcap, "%s: fdopendir on scratch directory %s: %s", label, scratch_name, strerror(errno));
        close(scanfd);
        close(fd);
        return -1;
    }
    /* Pass 1: verify every single entry before unlinking anything. */
    errno = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (!is_known_scratch_file(de->d_name)) {
            set_err(err, errcap, "%s: unknown file %s inside upgrade scratch %s; refusing", label, de->d_name, scratch_name);
            closedir(dp);
            close(fd);
            return -1;
        }
        struct stat est;
        if (fstatat(fd, de->d_name, &est, AT_SYMLINK_NOFOLLOW) != 0 || !check_own_reg(&est) || est.st_nlink != 1) {
            set_err(err, errcap, "%s: unexpected file %s inside upgrade scratch %s; refusing", label, de->d_name, scratch_name);
            closedir(dp);
            close(fd);
            return -1;
        }
        errno = 0;
    }
    int re = errno;
    closedir(dp);
    if (re != 0) {
        set_err(err, errcap, "%s: reading scratch directory %s: %s", label, scratch_name, strerror(re));
        close(fd);
        return -1;
    }
    /* Pass 2: remove only the verified known scratch files. */
    for (size_t i = 0; i < sizeof k_known_scratch_files / sizeof k_known_scratch_files[0]; i++) {
        if (unlinkat(fd, k_known_scratch_files[i], 0) != 0 && errno != ENOENT) {
            set_err(err, errcap, "%s: cannot remove scratch file %s/%s: %s", label, scratch_name, k_known_scratch_files[i],
                    strerror(errno));
            close(fd);
            return -1;
        }
    }
    close(fd);
    if (sfd_inout && *sfd_inout >= 0) {
        close(*sfd_inout);
        *sfd_inout = -1;
    }
    if (unlinkat(dirfd, scratch_name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
        set_err(err, errcap, "%s: cannot remove scratch directory %s: %s", label, scratch_name, strerror(errno));
        return -1;
    }
    return 0;
}

/* Scan dirfd for abandoned .<base>.upgrade-XXXXXX scratch directories from prior crashes and
 * remove verified private ones cleanly. Suspicious entries matching .<base>.upgrade-* fail
 * closed without modifying anything. */
static int cleanup_abandoned_scratch(int dirfd, const char *base, const char *label, char *err, size_t errcap)
{
    char pfx[NAME_MAX + 32];
    int pl = snprintf(pfx, sizeof pfx, ".%s.upgrade-", base);
    if (pl <= 0 || (size_t)pl >= sizeof pfx) {
        set_err(err, errcap, "%s: scratch prefix too long", label);
        return -1;
    }
    size_t pfx_len = (size_t)pl;
    size_t want_len = pfx_len + 6;
    int removed_any = 0;

    for (int pass = 0; pass < 8; pass++) {
        int scanfd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (scanfd < 0) {
            set_err(err, errcap, "%s: cannot scan catalog directory: %s", label, strerror(errno));
            return -1;
        }
        DIR *dp = fdopendir(scanfd);
        if (!dp) {
            set_err(err, errcap, "%s: fdopendir on catalog directory: %s", label, strerror(errno));
            close(scanfd);
            return -1;
        }
        char found[32][NAME_MAX + 1];
        int nfound = 0;
        int more = 0;
        errno = 0;
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (strncmp(de->d_name, pfx, pfx_len) != 0) {
                errno = 0;
                continue;
            }
            if (strlen(de->d_name) != want_len) {
                set_err(err, errcap, "%s: unexpected upgrade scratch entry %s; refusing", label, de->d_name);
                closedir(dp);
                return -1;
            }
            if (nfound < 32) {
                snprintf(found[nfound], sizeof found[nfound], "%s", de->d_name);
                nfound++;
            } else {
                more = 1;
            }
            errno = 0;
        }
        int re = errno;
        closedir(dp);
        if (re != 0) {
            set_err(err, errcap, "%s: reading catalog directory: %s", label, strerror(re));
            return -1;
        }
        for (int i = 0; i < nfound; i++) {
            if (remove_scratch_dir(dirfd, found[i], NULL, label, err, errcap) != 0) return -1;
            removed_any = 1;
        }
        if (!more) break;
        if (pass == 7) {
            set_err(err, errcap, "%s: too many abandoned upgrade scratch directories; refusing", label);
            return -1;
        }
    }
    if (removed_any && fsync(dirfd) != 0) {
        set_err(err, errcap, "%s: fsync catalog directory after scratch cleanup: %s", label, strerror(errno));
        return -1;
    }
    return 0;
}

static int create_scratch_dir(int dirfd, const char *dir, const struct stat *dir_st, const char *base,
                              char scratch_name[NAME_MAX + 1], char scratch_path[PATH_MAX], int *sfd_out, const char *label,
                              char *err, size_t errcap)
{
    *sfd_out = -1;
    scratch_name[0] = '\0';
    scratch_path[0] = '\0';
    const char *d = strcmp(dir, "/") == 0 ? "" : dir;
    if (snprintf(scratch_path, PATH_MAX, "%s/.%s.upgrade-XXXXXX", d, base) >= PATH_MAX) {
        set_err(err, errcap, "%s: scratch directory path too long", label);
        return -1;
    }
    if (!mkdtemp(scratch_path)) {
        set_err(err, errcap, "%s: cannot create private upgrade scratch directory: %s", label, strerror(errno));
        scratch_path[0] = '\0';
        return -1;
    }
    const char *slash = strrchr(scratch_path, '/');
    const char *sn = slash ? slash + 1 : scratch_path;
    if (snprintf(scratch_name, NAME_MAX + 1, "%s", sn) >= NAME_MAX + 1) {
        rmdir(scratch_path);
        scratch_path[0] = '\0';
        scratch_name[0] = '\0';
        set_err(err, errcap, "%s: scratch directory name too long", label);
        return -1;
    }
    int sfd = openat(dirfd, scratch_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (sfd < 0) {
        set_err(err, errcap, "%s: cannot open scratch directory %s: %s", label, scratch_name, strerror(errno));
        rmdir(scratch_path);
        scratch_path[0] = '\0';
        scratch_name[0] = '\0';
        return -1;
    }
    struct stat sst, pst, dst;
    if (fstat(sfd, &sst) != 0 || !S_ISDIR(sst.st_mode) || sst.st_uid != geteuid() || (sst.st_mode & 0777) != 0700 ||
        lstat(scratch_path, &pst) != 0 || pst.st_dev != sst.st_dev || pst.st_ino != sst.st_ino ||
        fstat(dirfd, &dst) != 0 || dst.st_dev != dir_st->st_dev || dst.st_ino != dir_st->st_ino) {
        set_err(err, errcap, "%s: scratch directory identity/permissions check failed; refusing", label);
        close(sfd);
        (void)unlinkat(dirfd, scratch_name, AT_REMOVEDIR);
        scratch_path[0] = '\0';
        scratch_name[0] = '\0';
        return -1;
    }
    *sfd_out = sfd;
    return 0;
}

/* Build an RFC 3986 SQLite file: URI with ?immutable=1 so SQLite performs zero writes and
 * creates no -wal/-shm files when no non-empty WAL exists. */
static int make_immutable_uri(const char *path, char *out, size_t cap)
{
    const char *p = path;
    const char *pfx;
    if (p[0] == '/') {
        pfx = "file://";
        while (p[0] == '/' && p[1] == '/') p++;
    } else {
        pfx = "file:";
    }
    size_t o = strlen(pfx);
    if (o + 16 >= cap) return -1;
    memcpy(out, pfx, o);
    for (; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '%' || c == '?' || c == '#' || c <= 0x20 || c >= 0x7f) {
            if (o + 3 + 13 >= cap) return -1;
            snprintf(out + o, 4, "%%%02X", (unsigned)c);
            o += 3;
        } else {
            if (o + 1 + 13 >= cap) return -1;
            out[o++] = (char)c;
        }
    }
    memcpy(out + o, "?immutable=1", 13);
    return 0;
}

/* ---- public metadata accessors ------------------------------------------------------------- */

int go_catalog_migration_count(void) { return APP_MIGRATION_COUNT; }

const char *go_catalog_migration_sha(int version)
{
    return version >= 1 && version <= APP_MIGRATION_COUNT ? app_migrations[version - 1].sha256 : "";
}

const char *go_catalog_migration_name(int version)
{
    return version >= 1 && version <= APP_MIGRATION_COUNT ? app_migrations[version - 1].name : "";
}

/* ---- shared schema_migrations validation --------------------------------------------------- */

/* Validate all rows of schema_migrations as a contiguous prefix 1..*cur of app_migrations[]
 * (checking version, name, sha256) and PRAGMA user_version == *cur.
 * allow_empty: 1 for fresh DB creation (--root init / new library), 0 for existing Go DBs.
 * 0 on valid, -1 with err on refusal. */
static int validate_prefix(sqlite3 *db, const char *label, int allow_empty, int *cur_out, char *err, size_t errcap)
{
    sqlite3_stmt *st = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(db, "SELECT version, name, sha256 FROM schema_migrations ORDER BY version", -1, &st, NULL) !=
        SQLITE_OK) {
        set_db_err(db, label, err, errcap);
        return -1;
    }
    int want = 1, step;
    while ((step = sqlite3_step(st)) == SQLITE_ROW) {
        if (sqlite3_column_type(st, 0) != SQLITE_INTEGER) {
            set_err(err, errcap, "%s: schema_migrations contains a non-integer version; refusing", label);
            goto done;
        }
        long long ver = sqlite3_column_int64(st, 0);
        if (ver > APP_MIGRATION_COUNT) {
            set_err(err, errcap, "%s: schema version %lld is newer than this program knows (%d); refusing", label, ver,
                    APP_MIGRATION_COUNT);
            goto done;
        }
        if (ver < 1 || ver != want) {
            set_err(err, errcap, "%s: schema_migrations has a gap at version %d (found %lld); refusing", label, want, ver);
            goto done;
        }
        const char *name = sqlite3_column_type(st, 1) == SQLITE_TEXT ? (const char *)sqlite3_column_text(st, 1) : NULL;
        const char *sum = sqlite3_column_type(st, 2) == SQLITE_TEXT ? (const char *)sqlite3_column_text(st, 2) : NULL;
        const app_migration *m = &app_migrations[want - 1];
        if (!name || strcmp(name, m->name) != 0) {
            set_err(err, errcap, "%s: migration %d was recorded with name %s, not this program's %s; refusing", label, want,
                    name ? name : "NULL", m->name);
            goto done;
        }
        if (!sum || strcmp(sum, m->sha256) != 0) {
            set_err(err, errcap,
                    "%s: migration %d (%s) was recorded with sha256 %s, not this program's %s; migrations are append-only",
                    label, want, m->name, sum ? sum : "NULL", m->sha256);
            goto done;
        }
        want++;
    }
    if (step != SQLITE_DONE) {
        set_db_err(db, label, err, errcap);
        goto done;
    }
    sqlite3_finalize(st);
    st = NULL;

    int cur = want - 1;
    if (!allow_empty && cur == 0) {
        set_err(err, errcap, "%s: schema_migrations is empty; not an initialized okphotosd catalog", label);
        goto done;
    }
    long long uv = -1;
    int uv_null = 1;
    if (query_int64(db, "PRAGMA user_version", NULL, &uv, &uv_null) != 0) {
        set_db_err(db, label, err, errcap);
        goto done;
    }
    if (uv_null || uv != cur) {
        set_err(err, errcap, "%s: user_version %lld does not match schema_migrations (%d); refusing", label, uv, cur);
        goto done;
    }
    *cur_out = cur;
    rc = 0;
done:
    sqlite3_finalize(st);
    return rc;
}

/* ---- shared migration runner (catalog.Migrate / WriteMigration) ---------------------------- */

int go_catalog_migrate_db(sqlite3 *db, int *schema, char *err, size_t errcap)
{
    sqlite3_stmt *st = NULL;
    int ok = 0;
    char now[21];
    fmt_utc(time(NULL), now);

    if (exec_sql(db, "PRAGMA foreign_keys = OFF; PRAGMA legacy_alter_table = ON;", err, errcap) != 0) return -1;
    if (exec_sql(db, "BEGIN IMMEDIATE", err, errcap) != 0) goto restore;
    if (exec_sql(db,
                 "CREATE TABLE IF NOT EXISTS schema_migrations (\n"
                 "\t\t\tversion    INTEGER PRIMARY KEY,\n"
                 "\t\t\tname       TEXT NOT NULL,\n"
                 "\t\t\tsha256     TEXT NOT NULL,\n"
                 "\t\t\tapplied_at TEXT NOT NULL\n"
                 "\t\t)",
                 err, errcap) != 0)
        goto rollback;

    int cur = 0;
    if (validate_prefix(db, "catalog", 1, &cur, err, errcap) != 0) goto rollback;

    for (int i = cur; i < APP_MIGRATION_COUNT; i++) {
        const app_migration *m = &app_migrations[i];
        if (mig_fail_at(m->version)) {
            set_err(err, errcap, "catalog: migration %s: injected failure", m->name);
            goto rollback;
        }
        char head[64];
        snprintf(head, sizeof head, "migration %s: ", m->name);
        size_t hl = (err && errcap > 0 && strlen(head) < errcap) ? strlen(head) : 0;
        if (exec_sql(db, m->sql, err ? err + hl : NULL, errcap > hl ? errcap - hl : 0) != 0) {
            if (err && hl > 0) memcpy(err, head, hl);
            goto rollback;
        }
        if (sqlite3_prepare_v2(db, "INSERT INTO schema_migrations(version, name, sha256, applied_at) VALUES(?,?,?,?)", -1, &st,
                               NULL) != SQLITE_OK ||
            sqlite3_bind_int(st, 1, m->version) != SQLITE_OK ||
            sqlite3_bind_text(st, 2, m->name, -1, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_bind_text(st, 3, m->sha256, -1, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_bind_text(st, 4, now, -1, SQLITE_STATIC) != SQLITE_OK || sqlite3_step(st) != SQLITE_DONE)
            goto sqlerr;
        sqlite3_finalize(st);
        st = NULL;
        char pragma[64];
        snprintf(pragma, sizeof pragma, "PRAGMA user_version=%d", m->version);
        if (exec_sql(db, pragma, err, errcap) != 0) goto rollback;
        mig_crash_at("mid_tx");
    }

    if (sqlite3_prepare_v2(db, "PRAGMA foreign_key_check", -1, &st, NULL) != SQLITE_OK) goto sqlerr;
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const char *tbl = (const char *)sqlite3_column_text(st, 0);
        set_err(err, errcap, "catalog: foreign key check failed after migrating (table %s)", tbl ? tbl : "?");
        goto rollback;
    }
    if (rc != SQLITE_DONE) goto sqlerr;
    sqlite3_finalize(st);
    st = NULL;

    if (exec_sql(db, "COMMIT", err, errcap) != 0) goto rollback;
    ok = 1;
    if (schema) *schema = APP_MIGRATION_COUNT;
    goto restore;

sqlerr:
    set_err(err, errcap, "catalog: %s", sqlite3_errmsg(db));
rollback:
    sqlite3_finalize(st);
    st = NULL;
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
restore:;
    char e2[256];
    if (exec_sql(db, "PRAGMA legacy_alter_table = OFF; PRAGMA foreign_keys = ON;", e2, sizeof e2) != 0 && ok) {
        set_err(err, errcap, "catalog: %s", e2);
        ok = 0;
    }
    return ok ? 0 : -1;
}

/* ---- pre-upgrade validation (read-only metadata & older-catalog checks) -------------------- */

/* Validate schema_migrations, user_version, and settings.library_id without running quick_check
 * (go_catalog_open runs quick_check once for current catalogs; older catalogs run full
 * integrity_check before upgrading). */
static int inspect_catalog_meta(sqlite3 *db, const char *path, int *cur_out, char lib_id[33], char *err, size_t errcap)
{
    int has_sm = table_exists(db, "schema_migrations");
    if (has_sm < 0) {
        set_db_err(db, path, err, errcap);
        return -1;
    }
    if (has_sm == 0) {
        set_err(err, errcap, "%s has no schema_migrations table: not a catalog of okphotosd", path);
        return -1;
    }
    if (validate_prefix(db, path, 0, cur_out, err, errcap) != 0) return -1;

    int has_set = table_exists(db, "settings");
    if (has_set < 0) {
        set_db_err(db, path, err, errcap);
        return -1;
    }
    if (has_set == 0) {
        set_err(err, errcap, "%s has no settings table: not a catalog of okphotosd", path);
        return -1;
    }
    char v[256] = "";
    int isnull = 1;
    if (query_text(db, "SELECT value FROM settings WHERE key = 'library_id'", NULL, v, sizeof v, &isnull) != 0) {
        set_db_err(db, path, err, errcap);
        return -1;
    }
    if (isnull || !is_hex32(v)) {
        set_err(err, errcap, "%s records no valid library_id (%s); refusing", path, isnull ? "none" : v);
        return -1;
    }
    memcpy(lib_id, v, 33);
    return 0;
}

static int check_older_live_work(sqlite3 *db, const char *path, char *err, size_t errcap)
{
    long long ops = 0, im = 0, vr = 0, un = 0;
    int isnull = 1;

    int has_ops = table_exists(db, "ops");
    if (has_ops != 1) {
        set_err(err, errcap, "%s: missing ops table; refusing to upgrade", path);
        return -1;
    }
    if (query_int64(db, "SELECT count(*) FROM ops WHERE state IN ('queued', 'running', 'retrying', 'blocked')", NULL, &ops,
                    &isnull) != 0) {
        set_err(err, errcap, "%s: cannot inspect ops table: %s", path, sqlite3_errmsg(db));
        return -1;
    }

    int has_imports = table_exists(db, "imports");
    if (has_imports < 0) {
        set_err(err, errcap, "%s: cannot inspect schema: %s", path, sqlite3_errmsg(db));
        return -1;
    }
    if (has_imports == 1 &&
        query_int64(db, "SELECT count(*) FROM imports WHERE state = 'running'", NULL, &im, &isnull) != 0) {
        set_err(err, errcap, "%s: cannot inspect imports table: %s", path, sqlite3_errmsg(db));
        return -1;
    }

    int has_vr = table_exists(db, "verify_runs");
    if (has_vr < 0) {
        set_err(err, errcap, "%s: cannot inspect schema: %s", path, sqlite3_errmsg(db));
        return -1;
    }
    if (has_vr == 1 &&
        query_int64(db, "SELECT count(*) FROM verify_runs WHERE state IN ('running', 'paused')", NULL, &vr, &isnull) != 0) {
        set_err(err, errcap, "%s: cannot inspect verify_runs table: %s", path, sqlite3_errmsg(db));
        return -1;
    }

    int has_assets = table_exists(db, "assets");
    if (has_assets != 1) {
        set_err(err, errcap, "%s: missing assets table; refusing to upgrade", path);
        return -1;
    }
    int has_copy_of = column_exists(db, "assets", "copy_of");
    if (has_copy_of < 0) {
        set_err(err, errcap, "%s: cannot inspect assets columns: %s", path, sqlite3_errmsg(db));
        return -1;
    }
    const char *un_sql = has_copy_of
                             ? "SELECT count(*) FROM assets WHERE copy_of IS NULL AND tier = '' AND import_id IS NOT NULL"
                             : "SELECT count(*) FROM assets WHERE tier = '' AND import_id IS NOT NULL";
    if (query_int64(db, un_sql, NULL, &un, &isnull) != 0) {
        set_err(err, errcap, "%s: cannot inspect assets table: %s", path, sqlite3_errmsg(db));
        return -1;
    }

    if (ops > 0 || im > 0 || vr > 0 || un > 0) {
        set_err(err, errcap,
                "%s: catalog records interrupted work in progress (imports %lld, storage ops %lld, verify runs %lld, unstored %lld); refusing to upgrade",
                path, im, ops, vr, un);
        return -1;
    }
    return 0;
}

static int check_older_structure(sqlite3 *db, const char *path, int cur, char *err, size_t errcap)
{
    if (table_exists(db, "assets_v1") != 0) {
        set_err(err, errcap, "%s: unexpected temporary table assets_v1 present; refusing to upgrade", path);
        return -1;
    }
    if (cur < 2 && (table_exists(db, "imports") != 0 || table_exists(db, "import_files") != 0)) {
        set_err(err, errcap, "%s: schema version %d already contains migration 2 tables; refusing to upgrade", path, cur);
        return -1;
    }
    if (cur < 3 && (table_exists(db, "verify_runs") != 0 || table_exists(db, "verify_findings") != 0)) {
        set_err(err, errcap, "%s: schema version %d already contains migration 3 tables; refusing to upgrade", path, cur);
        return -1;
    }
    if (cur < 4 && (column_exists(db, "assets", "copy_of") != 0 || column_exists(db, "assets", "copy_name") != 0 ||
                    column_exists(db, "assets", "file_sha256") != 0)) {
        set_err(err, errcap, "%s: schema version %d already contains migration 4 columns; refusing to upgrade", path, cur);
        return -1;
    }
    return 0;
}

/* ---- key row-count snapshot & post-upgrade transform verification -------------------------- */

static const char *const k_key_tables[] = {
    /* v1 tables (must exist in all valid catalogs cur >= 1) */
    "folders", "assets", "keywords", "asset_keywords", "collections", "collection_assets",
    "presets", "edit_history", "saved_filters", "batches", "ops", "backups",
    "cache_entries", "settings",
    /* v2 tables (exist when cur >= 2; added empty by migration 2) */
    "imports", "import_files",
    /* v3 tables (exist when cur >= 3; added empty by migration 3) */
    "verify_runs", "verify_findings",
};

#define KEY_TABLE_COUNT (sizeof k_key_tables / sizeof k_key_tables[0])
#define V1_TABLE_COUNT 14u
#define V2_TABLE_END 16u

typedef struct key_counts {
    int existed[KEY_TABLE_COUNT];
    long long rows[KEY_TABLE_COUNT];
    long long trashed_assets;
    long long edited_assets;
    long long picked_assets;
} key_counts;

static int snapshot_key_counts(sqlite3 *db, int cur, const char *path, key_counts *out, char *err, size_t errcap)
{
    memset(out, 0, sizeof *out);
    for (size_t i = 0; i < KEY_TABLE_COUNT; i++) {
        int ex = table_exists(db, k_key_tables[i]);
        if (ex < 0) {
            set_db_err(db, path, err, errcap);
            return -1;
        }
        int must_exist = (i < V1_TABLE_COUNT) || (i < V2_TABLE_END && cur >= 2) || (i >= V2_TABLE_END && cur >= 3);
        if (must_exist && ex != 1) {
            set_err(err, errcap, "%s: schema version %d missing required table %s; refusing to upgrade", path, cur,
                    k_key_tables[i]);
            return -1;
        }
        if (ex == 1) {
            char sql[128];
            int isnull = 1;
            snprintf(sql, sizeof sql, "SELECT count(*) FROM %s", k_key_tables[i]);
            if (query_int64(db, sql, NULL, &out->rows[i], &isnull) != 0 || isnull) {
                set_db_err(db, path, err, errcap);
                return -1;
            }
            out->existed[i] = 1;
        }
    }
    int isnull = 1;
    if (query_int64(db, "SELECT count(*) FROM assets WHERE trashed_at IS NOT NULL", NULL, &out->trashed_assets, &isnull) != 0 ||
        isnull ||
        query_int64(db, "SELECT count(*) FROM assets WHERE edit_json IS NOT NULL", NULL, &out->edited_assets, &isnull) != 0 ||
        isnull ||
        query_int64(db, "SELECT count(*) FROM assets WHERE flag = 'pick'", NULL, &out->picked_assets, &isnull) != 0 ||
        isnull) {
        set_db_err(db, path, err, errcap);
        return -1;
    }
    return 0;
}

static int verify_post_counts_and_transforms(sqlite3 *db, int orig_cur, const char *path, const key_counts *pre, char *err,
                                             size_t errcap)
{
    sqlite3_stmt *fk = NULL;
    if (sqlite3_prepare_v2(db, "PRAGMA foreign_key_check", -1, &fk, NULL) != SQLITE_OK) {
        set_db_err(db, path, err, errcap);
        return -1;
    }
    int fkr = sqlite3_step(fk);
    if (fkr == SQLITE_ROW) {
        const char *tbl = (const char *)sqlite3_column_text(fk, 0);
        set_err(err, errcap, "%s: post-upgrade foreign key check failed (table %s); refusing to install", path,
                tbl ? tbl : "?");
        sqlite3_finalize(fk);
        return -1;
    }
    sqlite3_finalize(fk);
    if (fkr != SQLITE_DONE) {
        set_db_err(db, path, err, errcap);
        return -1;
    }

    for (size_t i = 0; i < KEY_TABLE_COUNT; i++) {
        int ex = table_exists(db, k_key_tables[i]);
        if (ex != 1) {
            set_err(err, errcap, "%s: post-upgrade missing table %s; refusing to install", path, k_key_tables[i]);
            return -1;
        }
        char sql[128];
        long long post_n = 0;
        int isnull = 1;
        snprintf(sql, sizeof sql, "SELECT count(*) FROM %s", k_key_tables[i]);
        if (query_int64(db, sql, NULL, &post_n, &isnull) != 0 || isnull) {
            set_db_err(db, path, err, errcap);
            return -1;
        }
        long long want_n = pre->existed[i] ? pre->rows[i] : 0;
        if (post_n != want_n) {
            set_err(err, errcap, "%s: post-upgrade row count mismatch in %s (expected %lld, got %lld); refusing to install",
                    path, k_key_tables[i], want_n, post_n);
            return -1;
        }
    }

    long long post_trashed = 0, post_edited = 0, post_picked = 0;
    int isnull = 1;
    if (query_int64(db, "SELECT count(*) FROM assets WHERE trashed_at IS NOT NULL", NULL, &post_trashed, &isnull) != 0 ||
        isnull ||
        query_int64(db, "SELECT count(*) FROM assets WHERE edit_json IS NOT NULL", NULL, &post_edited, &isnull) != 0 ||
        isnull ||
        query_int64(db, "SELECT count(*) FROM assets WHERE flag = 'pick'", NULL, &post_picked, &isnull) != 0 || isnull) {
        set_db_err(db, path, err, errcap);
        return -1;
    }
    if (post_trashed != pre->trashed_assets || post_edited != pre->edited_assets || post_picked != pre->picked_assets) {
        set_err(err, errcap,
                "%s: post-upgrade asset state counts changed (trashed %lld/%lld, edited %lld/%lld, picked %lld/%lld); refusing to install",
                path, pre->trashed_assets, post_trashed, pre->edited_assets, post_edited, pre->picked_assets, post_picked);
        return -1;
    }

    if (orig_cur < 4 && APP_MIGRATION_COUNT >= 4) {
        if (table_exists(db, "assets_v1") != 0) {
            set_err(err, errcap, "%s: temporary table assets_v1 remained after migration 4; refusing to install", path);
            return -1;
        }
        if (column_exists(db, "assets", "copy_of") != 1 || column_exists(db, "assets", "copy_name") != 1 ||
            column_exists(db, "assets", "file_sha256") != 1) {
            set_err(err, errcap, "%s: migration 4 columns missing from assets after upgrade; refusing to install", path);
            return -1;
        }
        long long bad_defaults = 0;
        if (query_int64(db, "SELECT count(*) FROM assets WHERE copy_of IS NOT NULL OR copy_name <> '' OR file_sha256 IS NOT NULL",
                        NULL, &bad_defaults, &isnull) != 0 ||
            isnull || bad_defaults != 0) {
            set_err(err, errcap, "%s: migration 4 default column transform mismatch (%lld rows); refusing to install", path,
                    bad_defaults);
            return -1;
        }
        long long trig_n = 0;
        if (query_int64(db,
                        "SELECT count(*) FROM sqlite_master WHERE type = 'trigger' AND name IN "
                        "('ops_live_insert', 'ops_live_update', 'ops_live_delete')",
                        NULL, &trig_n, &isnull) != 0 ||
            isnull || trig_n != 3) {
            set_err(err, errcap, "%s: migration 4 ops_live triggers missing after upgrade (%lld/3); refusing to install", path,
                    trig_n);
            return -1;
        }
    }
    return 0;
}

/* ---- zero-copy WAL header & committed-frame inspection ------------------------------------- */

enum wal_scan_rc {
    WAL_SCAN_OK = 0,
    WAL_SCAN_CORRUPT = 1,
    WAL_SCAN_ERR = -1,
};

typedef struct wal_scan_info {
    int has_committed_tx;
    int has_committed_p1;
    int committed_p1_wal_ok;
    uint32_t committed_p1_uv;
} wal_scan_info;

/* Stream-verify only the -wal file (never copying the main database) using SQLite's exact WAL
 * checksum and commit-frame rules to recover committed page 1 metadata (user_version, WAL mode). */
static int inspect_wal_file(int dirfd, const char *wal_name, const struct stat *wal_st, uint32_t db_pgsz, const char *path,
                            wal_scan_info *out, char *err, size_t errcap)
{
    memset(out, 0, sizeof *out);
    int wfd = openat(dirfd, wal_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (wfd < 0) {
        set_err(err, errcap, "%s-wal: cannot open for inspection: %s", path, strerror(errno));
        return WAL_SCAN_ERR;
    }
    struct stat st1;
    if (fstat(wfd, &st1) != 0 || !same_file_meta(wal_st, &st1)) {
        set_err(err, errcap, "%s-wal changed during inspection; refusing", path);
        close(wfd);
        return WAL_SCAN_ERR;
    }
    if (st1.st_size == 0) {
        close(wfd);
        return WAL_SCAN_OK;
    }
    unsigned char hdr[32];
    if (st1.st_size < 32) {
        size_t sz = (size_t)st1.st_size;
        if (read_full(wfd, hdr, sz) != 1) {
            set_err(err, errcap, "%s-wal: read failed during inspection: %s", path, strerror(errno));
            close(wfd);
            return WAL_SCAN_ERR;
        }
        int all_zero = 1;
        for (size_t i = 0; i < sz; i++)
            if (hdr[i] != 0) all_zero = 0;
        struct stat st2;
        int same = (fstat(wfd, &st2) == 0 && same_file_meta(wal_st, &st2));
        close(wfd);
        if (!same) {
            set_err(err, errcap, "%s-wal changed during inspection; refusing", path);
            return WAL_SCAN_ERR;
        }
        return all_zero ? WAL_SCAN_OK : WAL_SCAN_CORRUPT;
    }

    if (read_full(wfd, hdr, sizeof hdr) != 1) {
        set_err(err, errcap, "%s-wal: reading header failed: %s", path, strerror(errno));
        close(wfd);
        return WAL_SCAN_ERR;
    }
    int all_zero = 1;
    for (size_t i = 0; i < sizeof hdr; i++)
        if (hdr[i] != 0) all_zero = 0;
    if (all_zero) {
        struct stat st2;
        int same = (fstat(wfd, &st2) == 0 && same_file_meta(wal_st, &st2));
        close(wfd);
        if (!same) {
            set_err(err, errcap, "%s-wal changed during inspection; refusing", path);
            return WAL_SCAN_ERR;
        }
        return WAL_SCAN_OK;
    }

    uint32_t magic = read_be32(hdr + 0);
    int big_endian;
    if (magic == 0x377f0682u)
        big_endian = 0;
    else if (magic == 0x377f0683u)
        big_endian = 1;
    else {
        close(wfd);
        return WAL_SCAN_CORRUPT;
    }

    uint32_t fmtver = read_be32(hdr + 4);
    uint32_t wal_pgsz = read_be32(hdr + 8);
    if (fmtver != 3007000u || wal_pgsz != db_pgsz) {
        close(wfd);
        return WAL_SCAN_CORRUPT;
    }
    uint32_t salt1 = read_be32(hdr + 16);
    uint32_t salt2 = read_be32(hdr + 20);
    uint32_t hc0 = read_be32(hdr + 24);
    uint32_t hc1 = read_be32(hdr + 28);
    uint32_t s0 = 0, s1 = 0;
    wal_cksum(hdr, 24, big_endian, &s0, &s1);
    if (s0 != hc0 || s1 != hc1) {
        close(wfd);
        return WAL_SCAN_CORRUPT;
    }

    unsigned char *page = malloc(wal_pgsz);
    if (!page) {
        set_err(err, errcap, "%s: out of memory inspecting WAL", path);
        close(wfd);
        return WAL_SCAN_ERR;
    }

    uint64_t off = 32;
    uint64_t fsz = (uint64_t)st1.st_size;
    uint64_t frame_sz = 24u + (uint64_t)wal_pgsz;
    int has_pending_p1 = 0, pending_p1_wal_ok = 0;
    uint32_t pending_p1_uv = 0;

    while (off + frame_sz <= fsz) {
        unsigned char fh[24];
        int r1 = read_full(wfd, fh, sizeof fh);
        if (r1 != 1) {
            set_err(err, errcap, "%s-wal: read failed during inspection: %s", path, r1 < 0 ? strerror(errno) : "short read");
            free(page);
            close(wfd);
            return WAL_SCAN_ERR;
        }
        int r2 = read_full(wfd, page, wal_pgsz);
        if (r2 != 1) {
            set_err(err, errcap, "%s-wal: read failed during inspection: %s", path, r2 < 0 ? strerror(errno) : "short read");
            free(page);
            close(wfd);
            return WAL_SCAN_ERR;
        }
        off += frame_sz;

        uint32_t pgno = read_be32(fh + 0);
        uint32_t db_pages = read_be32(fh + 4);
        uint32_t fs1 = read_be32(fh + 8);
        uint32_t fs2 = read_be32(fh + 12);
        uint32_t fc0 = read_be32(fh + 16);
        uint32_t fc1 = read_be32(fh + 20);
        if (pgno == 0u || fs1 != salt1 || fs2 != salt2) break;

        wal_cksum(fh, 8, big_endian, &s0, &s1);
        wal_cksum(page, wal_pgsz, big_endian, &s0, &s1);
        if (s0 != fc0 || s1 != fc1) break;

        if (pgno == 1u) {
            has_pending_p1 = 1;
            pending_p1_wal_ok = (memcmp(page, "SQLite format 3", 16) == 0 && page[18] == 2 && page[19] == 2);
            pending_p1_uv = read_be32(page + 60);
        }
        if (db_pages != 0u) {
            out->has_committed_tx = 1;
            if (has_pending_p1) {
                out->has_committed_p1 = 1;
                out->committed_p1_wal_ok = pending_p1_wal_ok;
                out->committed_p1_uv = pending_p1_uv;
                has_pending_p1 = 0;
            }
        }
    }
    free(page);

    struct stat st2;
    if (fstat(wfd, &st2) != 0 || !same_file_meta(wal_st, &st2)) {
        set_err(err, errcap, "%s-wal changed during inspection; refusing", path);
        close(wfd);
        return WAL_SCAN_ERR;
    }
    close(wfd);
    return WAL_SCAN_OK;
}

/* ---- durable non-clobbering pre-upgrade rollback copy -------------------------------------- */

static int pick_rollback_name(int dirfd, const char *base, int cur, char out[NAME_MAX + 1], const char *path, char *err,
                              size_t errcap)
{
    char stamp[17];
    fmt_stamp_utc(time(NULL), stamp);
    for (int k = 0; k < 1000; k++) {
        int n;
        if (k == 0)
            n = snprintf(out, NAME_MAX + 1, "%s.replaced-v%d-%s", base, cur, stamp);
        else
            n = snprintf(out, NAME_MAX + 1, "%s.replaced-v%d-%s-%d", base, cur, stamp, k);
        if (n <= 0 || n + 9 >= NAME_MAX + 1) {
            set_err(err, errcap, "%s: rollback filename too long", path);
            return -1;
        }
        char comp[NAME_MAX + 16];
        int ex = stat_at_nofollow(dirfd, out, NULL);
        if (ex < 0) {
            set_err(err, errcap, "%s: cannot check rollback target %s: %s", path, out, strerror(errno));
            return -1;
        }
        if (ex != 0) continue;

        static const char *const sfxs[] = {"-wal", "-shm", "-journal"};
        int busy = 0;
        for (size_t i = 0; i < 3; i++) {
            snprintf(comp, sizeof comp, "%s%s", out, sfxs[i]);
            int cx = stat_at_nofollow(dirfd, comp, NULL);
            if (cx < 0) {
                set_err(err, errcap, "%s: cannot check rollback companion %s: %s", path, comp, strerror(errno));
                return -1;
            }
            if (cx != 0) {
                busy = 1;
                break;
            }
        }
        if (!busy) return 0;
    }
    set_err(err, errcap, "%s: could not allocate a non-colliding pre-upgrade rollback filename", path);
    return -1;
}

/* Preserve an independent, private (0600), durable pre-upgrade rollback copy in dirfd without
 * ever clobbering unexpected files or leaving a hard link to the live catalog. */
static int install_rollback_copy(int dirfd, const char *base, const struct stat *orig_st, int sfd, int cur,
                                 char rollback_name[NAME_MAX + 1], const char *path, char *err, size_t errcap)
{
    rollback_name[0] = '\0';
    if (copy_file_at(dirfd, base, orig_st, sfd, "rollback.db", 1, path, err, errcap) != 0) return -1;
    if (fsync(sfd) != 0) {
        set_err(err, errcap, "%s: fsync scratch directory for rollback copy failed: %s", path, strerror(errno));
        return -1;
    }
    if (pick_rollback_name(dirfd, base, cur, rollback_name, path, err, errcap) != 0) return -1;

    int r = app_rename_noreplace(sfd, "rollback.db", dirfd, rollback_name);
    if (r != 0 && app_rename_noreplace_unsupported(errno)) {
        /* Filesystem without RENAME_NOREPLACE: link our independent scratch copy (never replaces,
         * never links to the live catalog), fsync dirfd, then remove the scratch entry. */
        r = linkat(sfd, "rollback.db", dirfd, rollback_name, 0);
        if (r == 0) {
            if (fsync(dirfd) != 0) {
                set_err(err, errcap, "%s: fsync catalog directory after rollback copy failed: %s", path, strerror(errno));
                return -1;
            }
            if (unlinkat(sfd, "rollback.db", 0) != 0 && errno != ENOENT) {
                set_err(err, errcap, "%s: removing scratch rollback link failed: %s", path, strerror(errno));
                return -1;
            }
            (void)fsync(sfd);
            return 0;
        }
    }
    if (r != 0) {
        set_err(err, errcap, "%s: preserving pre-upgrade rollback copy %s failed (refusing to clobber): %s", path,
                rollback_name, strerror(errno));
        rollback_name[0] = '\0';
        return -1;
    }
    if (fsync(dirfd) != 0) {
        set_err(err, errcap, "%s: fsync catalog directory after rollback copy failed: %s", path, strerror(errno));
        return -1;
    }
    return 0;
}

/* ---- go_catalog_upgrade / go_catalog_upgrade_staged ---------------------------------------- */

static int upgrade_catalog_impl(const char *path, int keep_rollback, char *err, size_t errcap)
{
    if (err && errcap > 0) err[0] = '\0';
    if (!path || !path[0]) {
        set_err(err, errcap, "catalog path is empty");
        return -1;
    }
    if (sqlite3_libversion_number() < 3031000) {
        set_err(err, errcap, "SQLite %s is too old (need 3.31.0 or newer)", sqlite3_libversion());
        return -1;
    }

    char dir[PATH_MAX], base[NAME_MAX + 1];
    if (split_path(path, dir, base) != 0) {
        set_err(err, errcap, "catalog path invalid or too long");
        return -1;
    }

    char wal_name[NAME_MAX + 32], shm_name[NAME_MAX + 32], jrn_name[NAME_MAX + 32];
    char bak_name[NAME_MAX + 32], tmp_name[NAME_MAX + 32];
    if (snprintf(wal_name, sizeof wal_name, "%s-wal", base) >= (int)sizeof wal_name ||
        snprintf(shm_name, sizeof shm_name, "%s-shm", base) >= (int)sizeof shm_name ||
        snprintf(jrn_name, sizeof jrn_name, "%s-journal", base) >= (int)sizeof jrn_name ||
        snprintf(bak_name, sizeof bak_name, "%s.pre-upgrade", base) >= (int)sizeof bak_name ||
        snprintf(tmp_name, sizeof tmp_name, "%s.pre-upgrade.tmp", base) >= (int)sizeof tmp_name) {
        set_err(err, errcap, "catalog path too long");
        return -1;
    }

    int dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0) {
        set_err(err, errcap, "%s: %s", dir, strerror(errno));
        return -1;
    }
    struct stat dir_st;
    if (fstat(dirfd, &dir_st) != 0 || !S_ISDIR(dir_st.st_mode) || dir_st.st_uid != geteuid() || (dir_st.st_mode & 022) != 0) {
        set_err(err, errcap, "%s is not a directory owned by this user (or is writable by others)", dir);
        close(dirfd);
        return -1;
    }

    /* 1. File checks (no symlink, regular file of this user, not group/other writable). */
    struct stat orig_st;
    int ex_orig = stat_at_nofollow(dirfd, base, &orig_st);
    if (ex_orig <= 0) {
        set_err(err, errcap, "%s: %s", path, strerror(ex_orig == 0 ? ENOENT : errno));
        close(dirfd);
        return -1;
    }
    if (!check_own_reg(&orig_st)) {
        set_err(err, errcap, "%s is not a regular file of this user (or is writable by others)", path);
        close(dirfd);
        return -1;
    }

    /* 2. Refuse unknown/interrupted upgrade artifacts or rollback journal before opening SQLite. */
    if (stat_at_nofollow(dirfd, bak_name, NULL) != 0) {
        set_err(err, errcap,
                "%s: an interrupted catalog upgrade left %s.pre-upgrade; refusing to touch the catalog (restore or resolve it first)",
                path, path);
        close(dirfd);
        return -1;
    }
    if (stat_at_nofollow(dirfd, tmp_name, NULL) != 0) {
        set_err(err, errcap, "%s: an interrupted catalog upgrade left %s.pre-upgrade.tmp; refusing to touch the catalog", path,
                path);
        close(dirfd);
        return -1;
    }
    if (stat_at_nofollow(dirfd, jrn_name, NULL) != 0) {
        set_err(err, errcap, "%s: has a rollback journal (%s-journal); refusing to touch the catalog", path, path);
        close(dirfd);
        return -1;
    }

    struct stat wal_st, shm_st;
    int has_wal = stat_at_nofollow(dirfd, wal_name, &wal_st);
    int has_shm = stat_at_nofollow(dirfd, shm_name, &shm_st);
    if (has_wal < 0 || has_shm < 0) {
        set_err(err, errcap, "%s: cannot inspect WAL companion files: %s", path, strerror(errno));
        close(dirfd);
        return -1;
    }
    if (has_wal && !check_own_reg(&wal_st)) {
        set_err(err, errcap, "%s-wal is not a regular file of this user (or is writable by others); refusing", path);
        close(dirfd);
        return -1;
    }
    if (has_shm && !check_own_reg(&shm_st)) {
        set_err(err, errcap, "%s-shm is not a regular file of this user (or is writable by others); refusing", path);
        close(dirfd);
        return -1;
    }

    /* 3. Inspect 100-byte SQLite WAL header directly (zero SQLite calls, zero writes). */
    int hfd = openat(dirfd, base, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (hfd < 0) {
        set_err(err, errcap, "%s: %s", path, strerror(errno));
        close(dirfd);
        return -1;
    }
    uint32_t db_pgsz = 0, hdr_uv = 0;
    int hok = check_sqlite_wal_header_fd(hfd, &orig_st, path, &db_pgsz, &hdr_uv, err, errcap);
    close(hfd);
    if (hok != 0) {
        close(dirfd);
        return -1;
    }

    /* 4. Clean ONLY verified owned abandoned scratch directories first (suspicious entries fail
     * closed without modifying anything). */
    if (cleanup_abandoned_scratch(dirfd, base, path, err, errcap) != 0) {
        close(dirfd);
        return -1;
    }

    /* Staged snapshot copies must be standalone (no -wal/-shm). */
    if (!keep_rollback && (has_wal || has_shm)) {
        set_err(err, errcap, "%s: staged catalog has -wal/-shm files; refusing", path);
        close(dirfd);
        return -1;
    }

    /* 5. Active WAL fast path (zero DB copy): never treat ?immutable=1 as definitive while a
     * non-empty -wal is active. Stream-verify only the -wal file to reject future/older/invalid
     * WAL states untouched, and let go_catalog_open() validate current-schema DBs (including
     * first-open crashes and mid-checkpoint WALs) safely. */
    if (has_wal && wal_st.st_size > 0) {
        wal_scan_info wi;
        int wrc = inspect_wal_file(dirfd, wal_name, &wal_st, db_pgsz, path, &wi, err, errcap);
        if (wrc == WAL_SCAN_ERR) {
            close(dirfd);
            return -1;
        }
        if (wrc == WAL_SCAN_CORRUPT) {
            if (hdr_uv >= 1u && hdr_uv < (uint32_t)APP_MIGRATION_COUNT)
                set_err(err, errcap, "%s: has -wal/-shm files from an interrupted session; refusing to upgrade", path);
            else
                set_err(err, errcap, "%s-wal has an invalid or unsupported WAL header; refusing", path);
            close(dirfd);
            return -1;
        }
        if (wi.has_committed_p1 && !wi.committed_p1_wal_ok) {
            set_err(err, errcap, "%s: active WAL switches database out of WAL mode; refusing", path);
            close(dirfd);
            return -1;
        }
        if (hdr_uv >= 1u && hdr_uv < (uint32_t)APP_MIGRATION_COUNT) {
            set_err(err, errcap, "%s: has -wal/-shm files from an interrupted session; refusing to upgrade", path);
            close(dirfd);
            return -1;
        }
        if (hdr_uv > (uint32_t)APP_MIGRATION_COUNT && hdr_uv <= 0x7fffffffu) {
            set_err(err, errcap, "%s: schema version %u is newer than this program knows (%d); refusing", path, hdr_uv,
                    APP_MIGRATION_COUNT);
            close(dirfd);
            return -1;
        }
        if (hdr_uv == (uint32_t)APP_MIGRATION_COUNT) {
            if (wi.has_committed_p1 && wi.committed_p1_uv != (uint32_t)APP_MIGRATION_COUNT) {
                if (wi.committed_p1_uv > (uint32_t)APP_MIGRATION_COUNT && wi.committed_p1_uv <= 0x7fffffffu)
                    set_err(err, errcap, "%s: schema version %u in active WAL is newer than this program knows (%d); refusing",
                            path, wi.committed_p1_uv, APP_MIGRATION_COUNT);
                else
                    set_err(err, errcap, "%s: active WAL records unexpected user_version %d (expected %d); refusing", path,
                            (int32_t)wi.committed_p1_uv, APP_MIGRATION_COUNT);
                close(dirfd);
                return -1;
            }
            /* Current schema with active WAL: no upgrade needed; go_catalog_open() validates
             * quick_check, schema_migrations, user_version, and library_id on live WAL open. */
            close(dirfd);
            return 0;
        }
        if (hdr_uv == 0u) {
            /* First-open crash candidate: allow go_catalog_open() only when committed WAL page 1
             * records the exact current schema user_version. */
            if (wi.has_committed_p1 && wi.committed_p1_uv == (uint32_t)APP_MIGRATION_COUNT) {
                close(dirfd);
                return 0;
            }
            if (wi.has_committed_p1 && wi.committed_p1_uv >= 1u && wi.committed_p1_uv < (uint32_t)APP_MIGRATION_COUNT) {
                set_err(err, errcap, "%s: has -wal/-shm files from an interrupted session; refusing to upgrade", path);
            } else if (wi.has_committed_p1 && wi.committed_p1_uv > (uint32_t)APP_MIGRATION_COUNT &&
                       wi.committed_p1_uv <= 0x7fffffffu) {
                set_err(err, errcap, "%s: schema version %u in active WAL is newer than this program knows (%d); refusing", path,
                        wi.committed_p1_uv, APP_MIGRATION_COUNT);
            } else {
                set_err(err, errcap, "%s: schema_migrations is empty; not an initialized okphotosd catalog", path);
            }
            close(dirfd);
            return -1;
        }
        set_err(err, errcap, "%s: invalid user_version %d with active WAL; refusing", path, (int32_t)hdr_uv);
        close(dirfd);
        return -1;
    }

    /* 6. No active WAL frames: ?immutable=1 is definitive (zero writes, zero copies, no duplicate
     * quick_check on current-schema launches). */
    int cur = 0;
    char lib_id[33] = "";
    char uri[PATH_MAX * 3 + 32];
    if (make_immutable_uri(path, uri, sizeof uri) != 0) {
        set_err(err, errcap, "%s: path too long for SQLite URI", path);
        close(dirfd);
        return -1;
    }
    sqlite3 *ro = NULL;
    if (sqlite3_open_v2(uri, &ro, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_NOFOLLOW, NULL) != SQLITE_OK) {
        set_err(err, errcap, "cannot inspect %s read-only: %s", path, ro ? sqlite3_errmsg(ro) : "out of memory");
        sqlite3_close(ro);
        close(dirfd);
        return -1;
    }
    sqlite3_extended_result_codes(ro, 1);

    if (inspect_catalog_meta(ro, path, &cur, lib_id, err, errcap) != 0) {
        char qc[256] = "";
        if (query_text(ro, "PRAGMA quick_check(1)", NULL, qc, sizeof qc, NULL) != 0 || strcmp(qc, "ok") != 0)
            set_err(err, errcap, "%s is damaged (quick_check: %s); refusing", path, qc[0] ? qc : sqlite3_errmsg(ro));
        sqlite3_close(ro);
        close(dirfd);
        return -1;
    }

    /* Current schema: no action, no writable open, no quick_check duplication. */
    if (cur == APP_MIGRATION_COUNT) {
        sqlite3_close(ro);
        close(dirfd);
        return 0;
    }

    /* Older valid prefix (1 <= cur < APP_MIGRATION_COUNT): finish strict read-only checks and
     * snapshot pre-upgrade key row counts before creating any scratch directory or copying. */
    if (has_wal || has_shm) {
        set_err(err, errcap, "%s: has -wal/-shm files from an interrupted session; refusing to upgrade", path);
        sqlite3_close(ro);
        close(dirfd);
        return -1;
    }
    if ((orig_st.st_mode & 0200) == 0) {
        set_err(err, errcap, "%s is read-only; refusing to upgrade", path);
        sqlite3_close(ro);
        close(dirfd);
        return -1;
    }
    char v[256] = "";
    if (query_text(ro, "PRAGMA integrity_check(1)", NULL, v, sizeof v, NULL) != 0 || strcmp(v, "ok") != 0) {
        set_err(err, errcap, "%s is damaged (integrity_check: %s); refusing to upgrade", path, v[0] ? v : sqlite3_errmsg(ro));
        sqlite3_close(ro);
        close(dirfd);
        return -1;
    }
    {
        sqlite3_stmt *fk = NULL;
        if (sqlite3_prepare_v2(ro, "PRAGMA foreign_key_check", -1, &fk, NULL) != SQLITE_OK) {
            set_db_err(ro, path, err, errcap);
            sqlite3_close(ro);
            close(dirfd);
            return -1;
        }
        int fkr = sqlite3_step(fk);
        if (fkr == SQLITE_ROW) {
            const char *tbl = (const char *)sqlite3_column_text(fk, 0);
            set_err(err, errcap, "%s: foreign key check failed before upgrade (table %s); refusing", path, tbl ? tbl : "?");
            sqlite3_finalize(fk);
            sqlite3_close(ro);
            close(dirfd);
            return -1;
        }
        sqlite3_finalize(fk);
        if (fkr != SQLITE_DONE) {
            set_err(err, errcap, "%s: foreign key check error: %s", path, sqlite3_errmsg(ro));
            sqlite3_close(ro);
            close(dirfd);
            return -1;
        }
    }
    key_counts pre_counts;
    if (check_older_structure(ro, path, cur, err, errcap) != 0 || check_older_live_work(ro, path, err, errcap) != 0 ||
        snapshot_key_counts(ro, cur, path, &pre_counts, err, errcap) != 0) {
        sqlite3_close(ro);
        close(dirfd);
        return -1;
    }
    sqlite3_close(ro);
    ro = NULL;

    /* 7. Create a fresh private 0700 scratch directory and copy the verified standalone catalog. */
    char scratch_name[NAME_MAX + 1] = "";
    char scratch_path[PATH_MAX] = "";
    int sfd = -1;
    sqlite3 *rw = NULL;

    if (create_scratch_dir(dirfd, dir, &dir_st, base, scratch_name, scratch_path, &sfd, path, err, errcap) != 0) {
        close(dirfd);
        return -1;
    }
    if (copy_file_at(dirfd, base, &orig_st, sfd, "upgrade.db", 1, path, err, errcap) != 0) goto fail_scratch;
    if (fsync(sfd) != 0) {
        set_err(err, errcap, "%s: fsync scratch directory: %s", path, strerror(errno));
        goto fail_scratch;
    }
    mig_crash_at("after_copy");

    /* 8. Upgrade the standalone copy transactionally using shared go_catalog_migrate_db(). */
    char scratch_db[PATH_MAX + 32];
    if (snprintf(scratch_db, sizeof scratch_db, "%s/upgrade.db", scratch_path) >= (int)sizeof scratch_db) {
        set_err(err, errcap, "%s: scratch db path too long", path);
        goto fail_scratch;
    }
    if (sqlite3_open_v2(scratch_db, &rw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW, NULL) !=
        SQLITE_OK) {
        set_err(err, errcap, "cannot open scratch copy of %s for upgrade: %s", path, rw ? sqlite3_errmsg(rw) : "out of memory");
        goto fail_scratch;
    }
    APP_SQLITE_NO_PERSIST_WAL(rw);
    sqlite3_extended_result_codes(rw, 1);
    sqlite3_busy_timeout(rw, 5000);
    if (query_text(rw, "PRAGMA journal_mode", NULL, v, sizeof v, NULL) != 0 || strcmp(v, "wal") != 0) {
        set_err(err, errcap, "%s: scratch journal mode is %s, not wal", path, v[0] ? v : sqlite3_errmsg(rw));
        goto fail_scratch;
    }
    if (exec_sql(rw, "PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL; PRAGMA temp_store=MEMORY;", err, errcap) != 0)
        goto fail_scratch;

    int new_schema = 0;
    if (go_catalog_migrate_db(rw, &new_schema, err, errcap) != 0) goto fail_scratch;

    /* 9. Verify upgraded copy (schema, integrity, FK, row counts & expected migration transforms,
     * library_id), truncate WAL checkpoint, close cleanly, verify WAL-free & fsync. */
    if (new_schema != APP_MIGRATION_COUNT) {
        set_err(err, errcap, "%s: upgraded schema is %d, expected %d", path, new_schema, APP_MIGRATION_COUNT);
        goto fail_scratch;
    }
    int post_cur = 0;
    if (validate_prefix(rw, path, 0, &post_cur, err, errcap) != 0 || post_cur != APP_MIGRATION_COUNT) {
        if (!err || !err[0]) set_err(err, errcap, "%s: post-upgrade schema validation failed", path);
        goto fail_scratch;
    }
    if (query_text(rw, "PRAGMA integrity_check(1)", NULL, v, sizeof v, NULL) != 0 || strcmp(v, "ok") != 0) {
        set_err(err, errcap, "%s: post-upgrade integrity_check failed (%s)", path, v[0] ? v : sqlite3_errmsg(rw));
        goto fail_scratch;
    }
    int isnull = 1;
    if (query_text(rw, "SELECT value FROM settings WHERE key = 'library_id'", NULL, v, sizeof v, &isnull) != 0 || isnull ||
        strcmp(v, lib_id) != 0) {
        set_err(err, errcap, "%s: library_id changed during upgrade", path);
        goto fail_scratch;
    }
    if (mig_drop_row()) (void)sqlite3_exec(rw, "DELETE FROM saved_filters WHERE id = (SELECT min(id) FROM saved_filters)", NULL, NULL, NULL);
    if (verify_post_counts_and_transforms(rw, cur, path, &pre_counts, err, errcap) != 0) goto fail_scratch;
    {
        sqlite3_stmt *cp = NULL;
        int cpok = 0;
        if (sqlite3_prepare_v2(rw, "PRAGMA wal_checkpoint(TRUNCATE)", -1, &cp, NULL) == SQLITE_OK &&
            sqlite3_step(cp) == SQLITE_ROW) {
            int busy = sqlite3_column_int(cp, 0);
            int wal_log = sqlite3_column_int(cp, 1);
            int ckpt = sqlite3_column_int(cp, 2);
            cpok = (busy == 0 && wal_log >= 0 && ckpt == wal_log);
        }
        sqlite3_finalize(cp);
        if (!cpok) {
            set_err(err, errcap, "%s: WAL checkpoint failed after upgrade", path);
            goto fail_scratch;
        }
    }
    if (sqlite3_close(rw) != SQLITE_OK) {
        set_err(err, errcap, "%s: close failed after upgrade: %s", path, sqlite3_errmsg(rw));
        rw = NULL;
        goto fail_scratch;
    }
    rw = NULL;

    if (stat_at_nofollow(sfd, "upgrade.db-wal", NULL) != 0 || stat_at_nofollow(sfd, "upgrade.db-shm", NULL) != 0 ||
        stat_at_nofollow(sfd, "upgrade.db-journal", NULL) != 0) {
        set_err(err, errcap, "%s: WAL/journal companion files remained after clean close of upgraded copy", path);
        goto fail_scratch;
    }
    {
        int ufd = openat(sfd, "upgrade.db", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (ufd < 0) {
            set_err(err, errcap, "%s: cannot reopen upgraded copy for fsync: %s", path, strerror(errno));
            goto fail_scratch;
        }
        struct stat ust;
        int uok = (fstat(ufd, &ust) == 0 && S_ISREG(ust.st_mode) && ust.st_uid == geteuid() &&
                   check_sqlite_wal_header_fd(ufd, NULL, path, NULL, NULL, err, errcap) == 0);
        if (uok && fchmod(ufd, orig_st.st_mode & 0644) != 0) {
            set_err(err, errcap, "%s: fchmod on upgraded copy failed: %s", path, strerror(errno));
            uok = 0;
        }
        if (uok && fsync(ufd) != 0) {
            set_err(err, errcap, "%s: fsync upgraded copy failed: %s", path, strerror(errno));
            uok = 0;
        }
        close(ufd);
        if (!uok) goto fail_scratch;
    }
    if (fsync(sfd) != 0) {
        set_err(err, errcap, "%s: fsync scratch directory before install failed: %s", path, strerror(errno));
        goto fail_scratch;
    }
    mig_crash_at("after_commit");

    /* 10. Recheck original identity/metadata and absence of sidecars right before preserving
     * rollback copy and atomic install. */
    struct stat now_st;
    if (stat_at_nofollow(dirfd, base, &now_st) != 1 || !same_file_meta(&orig_st, &now_st) ||
        stat_at_nofollow(dirfd, wal_name, NULL) != 0 || stat_at_nofollow(dirfd, shm_name, NULL) != 0 ||
        stat_at_nofollow(dirfd, jrn_name, NULL) != 0 || stat_at_nofollow(dirfd, bak_name, NULL) != 0 ||
        stat_at_nofollow(dirfd, tmp_name, NULL) != 0) {
        set_err(err, errcap, "%s: catalog or companion files changed during upgrade; refusing to install", path);
        goto fail_scratch;
    }

    char rollback_name[NAME_MAX + 1] = "";
    if (keep_rollback) {
        if (install_rollback_copy(dirfd, base, &orig_st, sfd, cur, rollback_name, path, err, errcap) != 0) goto fail_scratch;
        mig_crash_at("after_rollback");
        if (stat_at_nofollow(dirfd, base, &now_st) != 1 || !same_file_meta(&orig_st, &now_st) ||
            stat_at_nofollow(dirfd, wal_name, NULL) != 0 || stat_at_nofollow(dirfd, shm_name, NULL) != 0 ||
            stat_at_nofollow(dirfd, jrn_name, NULL) != 0 || stat_at_nofollow(dirfd, bak_name, NULL) != 0 ||
            stat_at_nofollow(dirfd, tmp_name, NULL) != 0) {
            set_err(err, errcap, "%s: catalog or companion files changed after rollback copy; refusing to install", path);
            goto fail_scratch;
        }
    }

    /* 11. Atomic install + durable directory fsync, then remove the empty scratch directory. */
    if (renameat(sfd, "upgrade.db", dirfd, base) != 0) {
        set_err(err, errcap, "%s: atomic install failed: %s", path, strerror(errno));
        goto fail_scratch;
    }
    if (fsync(dirfd) != 0) {
        set_err(err, errcap, "%s: fsync catalog directory after atomic install failed: %s", path, strerror(errno));
        close(sfd);
        close(dirfd);
        return -1;
    }
    mig_crash_at("after_install");

    close(sfd);
    sfd = -1;
    if (unlinkat(dirfd, scratch_name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
        set_err(err, errcap, "%s: upgrade installed but removing empty scratch directory %s failed: %s", path, scratch_name,
                strerror(errno));
        close(dirfd);
        return -1;
    }
    (void)fsync(dirfd);
    close(dirfd);
    if (keep_rollback)
        fprintf(stderr, "okphotos-native: go layout: upgraded catalog %s from schema %d to %d (rollback copy: %s)\n", path, cur,
                APP_MIGRATION_COUNT, rollback_name);
    else
        fprintf(stderr, "okphotos-native: go layout: upgraded staged catalog %s from schema %d to %d\n", path, cur,
                APP_MIGRATION_COUNT);
    return 0;

fail_scratch:
    if (rw) sqlite3_close(rw);
    {
        char cl_err[256] = "";
        (void)remove_scratch_dir(dirfd, scratch_name, &sfd, path, cl_err, sizeof cl_err);
    }
    if (sfd >= 0) close(sfd);
    close(dirfd);
    return -1;
}

int go_catalog_upgrade(const char *path, char *err, size_t errcap)
{
    return upgrade_catalog_impl(path, 1, err, errcap);
}

/* Explicit staged-snapshot upgrade API: upgrades a standalone staged backup/restore catalog
 * without creating or accumulating .replaced-* rollback copies in the restore workspace. */
int go_catalog_upgrade_staged(const char *path, char *err, size_t errcap)
{
    return upgrade_catalog_impl(path, 0, err, errcap);
}
