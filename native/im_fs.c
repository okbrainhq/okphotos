/* im_fs.c - paths inside ROOT (no symlink is ever followed), durable copies, hashing. */
#include "im.h"
#include "plat.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifndef O_NOATIME
#define O_NOATIME 0
#endif

int im_clean_abs(const char *p) {
    if (!p || p[0] != '/') return 0;
    if (strcmp(p, "/") == 0) return 1;
    size_t n = strlen(p);
    if (p[n - 1] == '/') return 0;
    for (const char *s = p; *s;) {
        /* s points at a '/' */
        const char *seg = s + 1, *e = strchr(seg, '/');
        size_t l = e ? (size_t)(e - seg) : strlen(seg);
        if (l == 0 || (l == 1 && seg[0] == '.') || (l == 2 && seg[0] == '.' && seg[1] == '.')) return 0;
        if (!e) break;
        s = e;
    }
    return 1;
}

/* Is p (clean, absolute) equal to dir or below it? Sets *rest to the part after dir + '/'. */
static int under(const char *dir, const char *p, const char **rest) {
    size_t n = strlen(dir);
    if (strncmp(p, dir, n) != 0) return 0;
    if (p[n] == 0) { *rest = p + n; return 1; }
    if (p[n] == '/') { *rest = p + n + 1; return 1; }
    return 0;
}

int im_area(const char *root, const char *p, const char **rel) {
    static const char *const areas[] = {"inbox", "originals"};
    const char *rest;
    *rel = "";
    if (!under(root, p, &rest)) return IM_AREA_OUTSIDE;
    for (int i = 0; i < 2; i++) {
        size_t l = strlen(areas[i]);
        if (strncmp(rest, areas[i], l) == 0 && (rest[l] == 0 || rest[l] == '/')) {
            *rel = rest[l] ? rest + l + 1 : rest + l;
            return i == 0 ? IM_AREA_INBOX : IM_AREA_ORIGINALS;
        }
    }
    return IM_AREA_LOCAL;
}

static int errno_code(int e) {
    switch (e) {
    case ENOENT: return IM_E_NOTFOUND;
    case ENOTDIR: return IM_E_NOTDIR;
    case ELOOP: case EACCES: case EPERM: case EMLINK: return IM_E_DENIED;
    case EEXIST: return IM_E_EXISTS;
    case ENOSPC: case EDQUOT: return IM_E_SPACE;
    }
    return IM_E_IO;
}

/* Opens ROOT/<areadir>: ROOT itself is trusted (the realpath the daemon resolved); areadir may
 * have several components ("originals/working"), each opened with O_NOFOLLOW. */
static int open_area(const char *root, const char *areadir) {
    int fd = app_open_beneath(root, areadir, 'd');
    if (fd >= 0) return fd;
    if (fd == -EISDIR || fd == -EINVAL) return -IM_E_NOTDIR;
    return -errno_code(-fd);
}

int im_open_in(const char *root, const char *areadir, const char *rel, int want) {
    int dfd = open_area(root, areadir);
    if (dfd < 0) return dfd;
    if (*rel == 0) {
        if (want == 'd') return dfd;
        close(dfd);
        return -IM_E_NOTDIR;
    }
    char *dup = im_strdup(rel);
    if (!dup) { close(dfd); return -IM_E_IO; }
    int rc = 0;
    for (char *seg = dup, *next; seg; seg = next) {
        next = strchr(seg, '/');
        if (next) *next++ = 0;
        int last = next == NULL;
        int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
        if (!last || want == 'd') flags |= O_DIRECTORY;
        else flags |= O_NOATIME; /* the source keeps its access time when we own it */
        int fd = openat(dfd, seg, flags);
        int e = errno;
        if (fd < 0 && e == EPERM && (flags & O_NOATIME)) fd = openat(dfd, seg, flags & ~O_NOATIME), e = errno;
        struct stat lst;
        if (fd < 0 && (e == ENOTDIR || e == ELOOP) && fstatat(dfd, seg, &lst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(lst.st_mode))
            e = ELOOP;
        close(dfd);
        dfd = -1;
        if (fd < 0) {
            /* A symlink (ELOOP, or ENOTDIR with O_DIRECTORY) is refused like a permission
             * problem: it is never followed. */
            rc = -errno_code(e);
            break;
        }
        dfd = fd;
        if (last && want == 'f') {
            struct stat st;
            int sr = fstat(fd, &st);
            if (sr != 0 || !S_ISREG(st.st_mode)) {
                rc = sr == 0 && S_ISDIR(st.st_mode) ? -IM_E_NOTDIR : -IM_E_DENIED;
                close(fd);
                dfd = -1;
                break;
            }
            /* Regular files are read blocking. */
            int fl = fcntl(fd, F_GETFL);
            if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
        }
    }
    free(dup);
    return rc < 0 ? rc : dfd;
}

int im_mkdirs_in(const char *root, const char *areadir, const char *rel) { return im_mkdirs_in_mode(root, areadir, rel, 0755); }

int im_mkdirs_in_mode(const char *root, const char *areadir, const char *rel, mode_t mode) {
    int dfd = open_area(root, areadir);
    if (dfd < 0 || *rel == 0) return dfd;
    char *dup = im_strdup(rel);
    if (!dup) { close(dfd); return -IM_E_IO; }
    int rc = 0;
    for (char *seg = dup, *next; seg; seg = next) {
        next = strchr(seg, '/');
        if (next) *next++ = 0;
        int created = 0;
        if (mkdirat(dfd, seg, mode) == 0) created = 1;
        else if (errno != EEXIST) { rc = -errno_code(errno); break; }
        int fd = openat(dfd, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) { rc = -errno_code(errno); break; }
        if (created) im_fsync_dir(dfd);
        close(dfd);
        dfd = fd;
    }
    free(dup);
    if (rc < 0) {
        if (dfd >= 0) close(dfd);
        return rc;
    }
    return dfd;
}

int im_fsync_dir(int dfd) { return fsync(dfd) == 0 || errno == EINVAL ? 0 : -1; }

int64_t im_free_bytes(const char *path) {
    struct statvfs sv;
    if (statvfs(path, &sv) != 0) return -1;
    return (int64_t)sv.f_bavail * (int64_t)sv.f_frsize;
}

int64_t im_mtime_ns(const struct stat *st) {
    return (int64_t)APP_STAT_MTIM(*st).tv_sec * 1000000000 + APP_STAT_MTIM(*st).tv_nsec;
}

#define IM_IOBUF (1u << 20)

int im_hash_fd(int fd, uint8_t sha[32], int64_t *n, ok_job *job) {
    uint8_t *buf = malloc(IM_IOBUF);
    if (!buf) return -IM_E_IO;
    im_sha256 h;
    im_sha256_init(&h);
    int64_t total = 0, off = 0;
    int rc = 0;
    for (;;) {
        if (job && ok_job_cancelled(job)) { rc = -IM_E_IO; errno = ECANCELED; break; }
        ssize_t k = pread(fd, buf, IM_IOBUF, off);
        if (k < 0) {
            if (errno == EINTR) continue;
            rc = -errno_code(errno);
            break;
        }
        if (k == 0) break;
        im_sha256_update(&h, buf, (size_t)k);
        off += k;
        total += k;
    }
    free(buf);
    if (rc == 0) im_sha256_final(&h, sha);
    if (n) *n = total;
    return rc;
}

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n) {
        ssize_t k = write(fd, p, n);
        if (k < 0) {
            if (errno == EINTR) continue;
            return -errno_code(errno);
        }
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

int im_copy_hash(int src, int dfd, const char *name, int64_t want_size, uint8_t sha[32],
                 int64_t *copied, ok_job *job) {
    int out = openat(dfd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (out < 0) return -errno_code(errno);
    uint8_t *buf = malloc(IM_IOBUF);
    int rc = buf ? 0 : -IM_E_IO;
    im_sha256 h;
    im_sha256_init(&h);
    int64_t off = 0;
    while (rc == 0) {
        if (job && ok_job_cancelled(job)) { rc = -IM_E_IO; errno = ECANCELED; break; }
        ssize_t k = pread(src, buf, IM_IOBUF, off);
        if (k < 0) {
            if (errno == EINTR) continue;
            rc = -errno_code(errno);
            break;
        }
        if (k == 0) break;
        im_sha256_update(&h, buf, (size_t)k);
        rc = write_all(out, buf, (size_t)k);
        off += k;
        if (want_size >= 0 && off > want_size) break; /* grew during the import */
    }
    free(buf);
    if (rc == 0 && fsync(out) != 0) rc = -errno_code(errno);
    if (close(out) != 0 && rc == 0) rc = -errno_code(errno);
    if (rc == 0) im_sha256_final(&h, sha);
    if (copied) *copied = off;
    if (rc != 0) unlinkat(dfd, name, 0);
    return rc;
}

/* ---- tier roots (app.h "Tier files") ------------------------------------------------------------ */

static const char *const tier_names[2] = {"working", "picked"};

void im_tiers_load(app *a, im_tiers *t) {
    for (int i = 0; i < 2; i++) {
        t->set[i] = app_tier_rel(a, tier_names[i], t->rel[i], sizeof t->rel[i]) == 0;
        if (!t->set[i]) t->rel[i][0] = 0;
    }
}

const char *im_tiers_find(const im_tiers *t, const char *orel, const char **folder) {
    for (int i = 0; i < 2; i++) {
        if (!t->set[i]) continue;
        const char *sub = t->rel[i] + 10; /* after "originals/" */
        size_t n = strlen(sub);
        if (strncmp(orel, sub, n) == 0 && (orel[n] == 0 || orel[n] == '/')) {
            if (folder) *folder = orel[n] ? orel + n + 1 : orel + n;
            return tier_names[i];
        }
    }
    return NULL;
}

/* The marker <tier root>/.okphotos/root.json (storage's st_marker_check): this library, this role. */
static int marker_ok(int dfd, const char *library_id, const char *role) {
    int md = openat(dfd, ".okphotos", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (md < 0) return 0;
    int fd = openat(md, "root.json", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    close(md);
    if (fd < 0) return 0;
    char buf[4096];
    struct stat st;
    ssize_t n = -1;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size < (off_t)sizeof buf) n = pread(fd, buf, sizeof buf - 1, 0);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;
    int ok = 0;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT CASE WHEN json_valid(?1) AND json_type(?1) = 'object' THEN"
                               " json_extract(?1, '$.format') = 'okphotos-root' AND json_type(?1, '$.version') = 'integer'"
                               " AND json_extract(?1, '$.version') = 1 AND json_extract(?1, '$.library_id') = ?2"
                               " AND json_extract(?1, '$.role') = ?3 ELSE 0 END", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, buf, (int)n, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, library_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 3, role, -1, SQLITE_STATIC);
        ok = sqlite3_step(q) == SQLITE_ROW && sqlite3_column_int(q, 0) == 1;
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    return ok;
}

int im_tier_dir(app *a, const char *tier, char *out, size_t cap) {
    out[0] = 0;
    int r = app_tier_rel(a, tier, out, cap);
    if (r == 1) return IM_TIER_UNSET;
    if (r != 0) {
        out[0] = 0;
        return IM_TIER_INVALID;
    }
    int fd = app_open_beneath(a->root, out, 'd');
    if (fd < 0) return IM_TIER_OFFLINE;
    int ok = marker_ok(fd, a->library_id, tier);
    close(fd);
    return ok ? IM_TIER_ONLINE : IM_TIER_OFFLINE;
}
