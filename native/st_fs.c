/* st_fs.c - confined file operations (see st_fs.h). */
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "plat.h"
#include "st_fs.h"
#include "st_util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#ifndef __APPLE__
#include <linux/openat2.h>
#include <sys/syscall.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define ST_BLOCK (1 << 20)
#ifndef __APPLE__
#define RESOLVE_FLAGS (RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV)

static int xopenat2(int dirfd, const char *rel, int flags, mode_t mode) {
    struct open_how how;
    memset(&how, 0, sizeof how);
    how.flags = (uint64_t)(flags | O_CLOEXEC);
    how.mode = (flags & O_CREAT) ? mode : 0;
    how.resolve = RESOLVE_FLAGS;
    for (;;) {
        long fd = syscall(SYS_openat2, dirfd, rel, &how, sizeof how);
        if (fd >= 0) return (int)fd;
        if (errno == EINTR) continue;
        if (errno == ENOSYS || errno == E2BIG) return -EOPNOTSUPP; /* fail closed: no fallback */
        if (errno == ELOOP || errno == EXDEV) return ST_E_TYPE;     /* a symlink or a mount */
        return -errno;
    }
}
#else
/* macOS confined open: walk rel one segment at a time below dirfd with O_NOFOLLOW and check
 * st_dev against dirfd at every step (enforces BENEATH, NO_SYMLINKS and NO_XDEV). */
static int xopenat2(int dirfd, const char *rel, int flags, mode_t mode) {
    if (!rel || !*rel || rel[0] == '/') return ST_E_BADPATH;
    struct stat rst;
    if (fstat(dirfd, &rst) < 0) return -errno;
    dev_t root_dev = rst.st_dev;
    int cur = dirfd, owned = 0;
    const char *s = rel;
    char seg[256];
    for (;;) {
        const char *e = strchr(s, '/');
        size_t k = e ? (size_t)(e - s) : strlen(s);
        if (k == 0 || k >= sizeof seg || (k == 1 && s[0] == '.') || (k == 2 && s[0] == '.' && s[1] == '.')) {
            if (owned) close(cur);
            return ST_E_BADPATH;
        }
        memcpy(seg, s, k);
        seg[k] = 0;
        int last = (e == NULL);
        int fl = last ? (flags | O_NOFOLLOW | O_CLOEXEC) : (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        mode_t om = (last && (fl & O_CREAT)) ? mode : 0;
        int nfd;
        do {
            nfd = openat(cur, seg, fl, om);
        } while (nfd < 0 && errno == EINTR);
        if (nfd < 0) {
            int err = app_openat_dir_errno(cur, seg, errno);
            if (owned) close(cur);
            return err == ELOOP ? ST_E_TYPE : -err;
        }
        struct stat st;
        if (fstat(nfd, &st) < 0) {
            int err = errno;
            close(nfd);
            if (owned) close(cur);
            return -err;
        }
        if (st.st_dev != root_dev) {
            close(nfd);
            if (owned) close(cur);
            return ST_E_TYPE;
        }
        if (owned) close(cur);
        cur = nfd;
        owned = 1;
        if (last) return cur;
        s = e + 1;
    }
}
#endif

int st_rel_ok(const char *rel, int internal) {
    if (!rel || !*rel || rel[0] == '/') return 0;
    size_t n = strlen(rel);
    if (n > 4000 || rel[n - 1] == '/') return 0;
    const char *s = rel;
    while (*s) {
        const char *e = strchr(s, '/');
        size_t k = e ? (size_t)(e - s) : strlen(s);
        if (k == 0 || k > 255) return 0;
        if ((k == 1 && s[0] == '.') || (k == 2 && s[0] == '.' && s[1] == '.')) return 0;
        if (!internal && k >= 9 && !strncmp(s, ".okphotos", 9)) return 0;
        for (size_t i = 0; i < k; i++)
            if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f || s[i] == '\\') return 0;
        s += k;
        if (*s == '/') s++;
    }
    return 1;
}

int st_open_abs_dir(const char *abs) {
    if (!abs || abs[0] != '/') return -EINVAL;
    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -errno;
    if (!abs[1]) return fd;
    const char *s = abs + 1;
    char seg[256];
    while (*s) {
        const char *e = strchr(s, '/');
        size_t k = e ? (size_t)(e - s) : strlen(s);
        if (k == 0 || k >= sizeof seg || (k == 1 && s[0] == '.') || (k == 2 && s[0] == '.' && s[1] == '.')) {
            close(fd);
            return -EINVAL;
        }
        memcpy(seg, s, k);
        seg[k] = 0;
        int nfd = openat(fd, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int err = nfd < 0 ? app_openat_dir_errno(fd, seg, errno) : 0;
        close(fd);
        if (nfd < 0) return err == ELOOP ? ST_E_TYPE : -err;
        fd = nfd;
        s += k;
        if (*s == '/') s++;
    }
    return fd;
}

int st_open_dir(int dirfd, const char *rel) {
    if (!rel || !*rel) {
        int fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        return fd < 0 ? -errno : fd;
    }
    if (!st_rel_ok(rel, 1)) return ST_E_BADPATH;
    return xopenat2(dirfd, rel, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
}

int st_open_file(int dirfd, const char *rel) {
    if (!st_rel_ok(rel, 1)) return ST_E_BADPATH;
    int fd = xopenat2(dirfd, rel, O_RDONLY | O_NOFOLLOW | O_NONBLOCK, 0);
    if (fd < 0) return fd;
    struct stat st;
    if (fstat(fd, &st) < 0) { int e = -errno; close(fd); return e; }
    if (!S_ISREG(st.st_mode)) { close(fd); return ST_E_TYPE; }
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    return fd;
}

/* Opens the parent directory of rel and copies its last segment into base. */
static int open_parent(int dirfd, const char *rel, char *base, size_t cap) {
    if (!st_rel_ok(rel, 1)) return ST_E_BADPATH;
    const char *slash = strrchr(rel, '/');
    const char *b = slash ? slash + 1 : rel;
    if (strlen(b) >= cap) return -ENAMETOOLONG;
    strcpy(base, b);
    if (!slash) {
        int fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        return fd < 0 ? -errno : fd;
    }
    char dir[4096];
    size_t k = (size_t)(slash - rel);
    if (k >= sizeof dir) return -ENAMETOOLONG;
    memcpy(dir, rel, k);
    dir[k] = 0;
    return xopenat2(dirfd, dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
}

int st_mkdirall(int dirfd, const char *rel) {
    if (!st_rel_ok(rel, 1)) return ST_E_BADPATH;
    int fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -errno;
    const char *s = rel;
    char seg[256];
    while (*s) {
        const char *e = strchr(s, '/');
        size_t k = e ? (size_t)(e - s) : strlen(s);
        memcpy(seg, s, k);
        seg[k] = 0;
        int created = 0;
        if (mkdirat(fd, seg, 0755) == 0) created = 1;
        else if (errno != EEXIST) { int err = -errno; close(fd); return err; }
        if (created && fsync(fd) < 0) { int err = -errno; close(fd); return err; }
        int nfd = xopenat2(fd, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
        close(fd);
        if (nfd < 0) return nfd == -ENOTDIR ? ST_E_TYPE : nfd;
        fd = nfd;
        s += k;
        if (*s == '/') s++;
    }
    close(fd);
    return 0;
}

int st_stat(int dirfd, const char *rel, int64_t *size, struct timespec *mtime) {
    char base[256];
    int pfd = open_parent(dirfd, rel, base, sizeof base);
    if (pfd < 0) return pfd;
    struct stat st;
    int r = fstatat(pfd, base, &st, AT_SYMLINK_NOFOLLOW);
    int err = errno;
    close(pfd);
    if (r < 0) return -err;
    if (!S_ISREG(st.st_mode)) return ST_E_TYPE;
    if (size) *size = (int64_t)st.st_size;
    if (mtime) *mtime = APP_STAT_MTIM(st);
    return 0;
}

/* 1 when dir pfd holds a name equal to base under ASCII case folding (STORAGE.md 5.1). */
static int has_name_fold(int pfd, const char *base) {
    int dfd = dup(pfd);
    if (dfd < 0) return -errno;
    DIR *d = fdopendir(dfd);
    if (!d) { int e = -errno; close(dfd); return e; }
    rewinddir(d);
    int found = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcasecmp(de->d_name, base)) { found = 1; break; }
    }
    closedir(d);
    return found;
}

int st_exists_fold(int dirfd, const char *rel) {
    char base[256];
    int pfd = open_parent(dirfd, rel, base, sizeof base);
    if (pfd == -ENOENT) return 0;
    if (pfd < 0) return pfd;
    int r = has_name_fold(pfd, base);
    close(pfd);
    return r;
}

static int write_all(int fd, const unsigned char *p, size_t n) {
    while (n) {
        ssize_t k = write(fd, p, n);
        if (k < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (k == 0) return ST_E_SHORT;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

typedef struct put_src { int fd; const unsigned char *mem; size_t memn, off; } put_src;

static int put_common(int dirfd, const char *rel, put_src *src, int64_t size, const char *tag,
                      uint8_t sha[32], const struct timespec *mtime, st_cancel_fn cancel, void *cu) {
    char base[256], part[300];
    if (!tag || !*tag || strchr(tag, '/')) return ST_E_BADPATH;
    int pfd = open_parent(dirfd, rel, base, sizeof base);
    if (pfd < 0) return pfd;
    int r = has_name_fold(pfd, base);
    if (r != 0) { close(pfd); return r > 0 ? -EEXIST : r; }
    if ((size_t)snprintf(part, sizeof part, ".%s.part-%s", base, tag) >= sizeof part) { close(pfd); return -ENAMETOOLONG; }
    unlinkat(pfd, part, 0); /* a leftover of this owner (STORAGE.md 8.1 put) */
    int fd = openat(pfd, part, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) { int e = -errno; close(pfd); return e; }
    st_sha256 h;
    st_sha256_init(&h);
    unsigned char *buf = src->mem ? NULL : malloc(ST_BLOCK);
    int err = 0;
    int64_t left = size;
    if (!src->mem && !buf) err = -ENOMEM;
    while (!err && left > 0) {
        if (cancel && cancel(cu)) { err = ST_E_CANCEL; break; }
        size_t want = left > ST_BLOCK ? ST_BLOCK : (size_t)left;
        const unsigned char *p;
        size_t got;
        if (src->mem) {
            if (src->off + want > src->memn) { err = ST_E_SHORT; break; }
            p = src->mem + src->off;
            got = want;
            src->off += want;
        } else {
            ssize_t k = read(src->fd, buf, want);
            if (k < 0) { if (errno == EINTR) continue; err = -errno; break; }
            if (k == 0) { err = ST_E_SHORT; break; }
            p = buf;
            got = (size_t)k;
        }
        st_sha256_update(&h, p, got);
        err = write_all(fd, p, got);
        left -= (int64_t)got;
    }
    if (!err && !src->mem) {
        /* more bytes than announced is a short write too (STORAGE.md 5.2 step 3) */
        unsigned char extra;
        ssize_t k;
        do k = read(src->fd, &extra, 1); while (k < 0 && errno == EINTR);
        if (k > 0) err = ST_E_SHORT;
    }
    free(buf);
    if (!err && fsync(fd) < 0) err = -errno;
    if (close(fd) < 0 && !err) err = -errno;
    if (!err && mtime) {
        struct timespec ts[2] = {*mtime, *mtime};
        (void)utimensat(pfd, part, ts, AT_SYMLINK_NOFOLLOW);
    }
    if (!err) {
        r = has_name_fold(pfd, base);
        if (r) err = r > 0 ? -EEXIST : r;
    }
#ifdef __APPLE__
    if (!err && app_rename_noreplace(pfd, part, pfd, base) < 0) err = -errno;
#else
    if (!err && syscall(SYS_renameat2, pfd, part, pfd, base, RENAME_NOREPLACE) < 0) err = -errno;
#endif
    if (!err && fsync(pfd) < 0) err = -errno;
    if (err) unlinkat(pfd, part, 0);
    close(pfd);
    if (!err && sha) st_sha256_final(&h, sha);
    return err;
}

int st_put_fd(int dirfd, const char *rel, int srcfd, int64_t size, const char *tag, uint8_t sha[32],
              const struct timespec *mtime, st_cancel_fn cancel, void *cu) {
    put_src s = {srcfd, NULL, 0, 0};
    if (size < 0) return -EINVAL;
    return put_common(dirfd, rel, &s, size, tag, sha, mtime, cancel, cu);
}

int st_put_mem(int dirfd, const char *rel, const void *buf, size_t n, const char *tag) {
    put_src s = {-1, buf ? buf : (const void *)"", n, 0};
    return put_common(dirfd, rel, &s, (int64_t)n, tag, NULL, NULL, NULL, NULL);
}

int st_fetch(int dirfd, const char *rel, uint8_t sha[32], int64_t *n, st_cancel_fn cancel, void *cu) {
    int fd = st_open_file(dirfd, rel);
    if (fd < 0) return fd;
    unsigned char *buf = malloc(ST_BLOCK);
    if (!buf) { close(fd); return -ENOMEM; }
    st_sha256 h;
    st_sha256_init(&h);
    int64_t total = 0;
    int err = 0;
    for (;;) {
        if (cancel && cancel(cu)) { err = ST_E_CANCEL; break; }
        ssize_t k = read(fd, buf, ST_BLOCK);
        if (k < 0) { if (errno == EINTR) continue; err = -errno; break; }
        if (k == 0) break;
        st_sha256_update(&h, buf, (size_t)k);
        total += k;
    }
    free(buf);
    close(fd);
    if (err) return err;
    st_sha256_final(&h, sha);
    if (n) *n = total;
    return 0;
}

int st_read_small(int dirfd, const char *rel, char *buf, size_t cap, size_t *n) {
    int fd = st_open_file(dirfd, rel);
    if (fd < 0) return fd;
    size_t got = 0;
    int err = 0;
    while (got < cap - 1) {
        ssize_t k = read(fd, buf + got, cap - 1 - got);
        if (k < 0) { if (errno == EINTR) continue; err = -errno; break; }
        if (k == 0) break;
        got += (size_t)k;
    }
    if (!err && got == cap - 1) {
        char c;
        if (read(fd, &c, 1) > 0) err = -EFBIG;
    }
    close(fd);
    if (err) return err;
    buf[got] = 0;
    if (n) *n = got;
    return 0;
}

int st_rename2(int fromfd, const char *from, int tofd, const char *to) {
    char fb[256], tb[256];
    int fp = open_parent(fromfd, from, fb, sizeof fb);
    if (fp < 0) return fp;
    int tp = open_parent(tofd, to, tb, sizeof tb);
    if (tp < 0) { close(fp); return tp; }
    struct stat st;
    int err = 0;
    if (fstatat(fp, fb, &st, AT_SYMLINK_NOFOLLOW) < 0) err = -errno;
    else if (!S_ISREG(st.st_mode)) err = ST_E_TYPE;
    if (!err) {
        int r = has_name_fold(tp, tb);
        /* a rename that only changes the case of a name in one directory is allowed */
        struct stat a, b;
        int same_dir = fstat(fp, &a) == 0 && fstat(tp, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
        if (r > 0 && !(same_dir && !strcasecmp(fb, tb) && strcmp(fb, tb))) err = -EEXIST;
        else if (r < 0) err = r;
    }
#ifdef __APPLE__
    if (!err && app_rename_noreplace(fp, fb, tp, tb) < 0) err = -errno;
#else
    if (!err && syscall(SYS_renameat2, fp, fb, tp, tb, RENAME_NOREPLACE) < 0) err = -errno;
#endif
    if (!err && fsync(tp) < 0) err = -errno;
    if (!err && fsync(fp) < 0) err = -errno;
    close(fp);
    close(tp);
    return err;
}

int st_rename(int dirfd, const char *from, const char *to) { return st_rename2(dirfd, from, dirfd, to); }

int st_remove(int dirfd, const char *rel) {
    char base[256];
    int pfd = open_parent(dirfd, rel, base, sizeof base);
    if (pfd == -ENOENT) return 0;
    if (pfd < 0) return pfd;
    struct stat st;
    int err = 0;
    if (fstatat(pfd, base, &st, AT_SYMLINK_NOFOLLOW) < 0) err = errno == ENOENT ? 1 : -errno;
    else if (S_ISDIR(st.st_mode)) err = ST_E_TYPE; /* never removes a directory */
    if (!err && unlinkat(pfd, base, 0) < 0) err = errno == ENOENT ? 1 : -errno;
    if (!err && fsync(pfd) < 0) err = -errno;
    close(pfd);
    return err == 1 ? 0 : err;
}

int st_rmdir_empty(int dirfd, const char *rel) {
    char base[256];
    int pfd = open_parent(dirfd, rel, base, sizeof base);
    if (pfd < 0) return pfd == -ENOENT ? 0 : pfd;
    int r = unlinkat(pfd, base, AT_REMOVEDIR);
    int err = r < 0 ? (errno == ENOENT || errno == ENOTEMPTY || errno == EEXIST ? 0 : -errno) : 0;
    if (!r) fsync(pfd);
    close(pfd);
    return err;
}

static int cmp_names(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int walk_dir(int dfd, sb *path, int top, int skip_marker, st_walk_fn fn, st_walk_fn bad, void *user, int depth) {
    if (depth > 64) return -ELOOP;
    int d2 = dup(dfd);
    if (d2 < 0) return -errno;
    DIR *d = fdopendir(d2);
    if (!d) { int e = -errno; close(d2); return e; }
    rewinddir(d);
    char **names = NULL;
    size_t n = 0, cap = 0;
    struct dirent *de;
    int err = 0;
    for (;;) {
        errno = 0;
        if (!(de = readdir(d))) {
            if (errno) err = -errno; /* a listing cut short is an error, never "fewer files" */
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (top && skip_marker && !strcmp(de->d_name, ST_MARKER_DIR)) continue;
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 32;
            char **nn = realloc(names, nc * sizeof *nn);
            if (!nn) { err = -ENOMEM; break; }
            names = nn;
            cap = nc;
        }
        if (!(names[n] = strdup(de->d_name))) { err = -ENOMEM; break; }
        n++;
    }
    closedir(d);
    if (!err && n) qsort(names, n, sizeof *names, cmp_names);
    size_t keep = path->n;
    for (size_t i = 0; i < n && !err; i++) {
        path->n = keep;
        if (keep) sb_putn(path, "/", 1);
        sb_puts(path, names[i]);
        if (path->oom) { err = -ENOMEM; break; }
        struct stat st;
        if (fstatat(dfd, names[i], &st, AT_SYMLINK_NOFOLLOW) < 0) {
            if (errno == ENOENT) continue;
            err = -errno;
            if (bad) err = bad(path->p, -1, 0, user); /* unreadable: reported, never "absent" */
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            int cfd = openat(dfd, names[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (cfd < 0) {
                if (errno == ENOENT) continue;
                err = -errno;
                if (bad) err = bad(path->p, -1, 0, user);
                continue;
            }
            struct stat pst;
            if (fstat(dfd, &pst) == 0 && pst.st_dev != st.st_dev) { /* another mount: never entered */
                close(cfd);
                if (bad) err = bad(path->p, 0, 0, user);
                continue;
            }
            size_t at = path->n;
            err = walk_dir(cfd, path, 0, skip_marker, fn, bad, user, depth + 1);
            close(cfd);
            if (err && bad && err != ST_E_CANCEL && err != -ENOMEM && !path->oom) {
                /* a folder that could not be read to the end: everything below it is unknown */
                path->n = at;
                path->p[at] = 0;
                err = bad(path->p, -1, 0, user);
            }
        } else if (S_ISREG(st.st_mode)) {
            err = fn(path->p, (int64_t)st.st_size, APP_STAT_MTIM(st).tv_sec, user);
        } else if (bad) {
            err = bad(path->p, (int64_t)st.st_size, APP_STAT_MTIM(st).tv_sec, user);
        }
    }
    path->n = keep;
    if (path->p) path->p[keep] = 0;
    for (size_t i = 0; i < n; i++) free(names[i]);
    free(names);
    return err;
}

int st_walk(int dirfd, const char *rel, int skip_marker, st_walk_fn fn, st_walk_fn bad, void *user) {
    int dfd = st_open_dir(dirfd, rel ? rel : "");
    if (dfd < 0) return dfd;
    sb path;
    sb_init(&path);
    if (rel && *rel) sb_puts(&path, rel);
    int err = walk_dir(dfd, &path, !(rel && *rel), skip_marker, fn, bad, user, 0);
    sb_free(&path);
    close(dfd);
    return err;
}

int st_free_space(int dirfd, int64_t *free_bytes, int64_t *total_bytes) {
    struct statvfs v;
    if (fstatvfs(dirfd, &v) < 0) return -errno;
    if (free_bytes) *free_bytes = (int64_t)v.f_bavail * (int64_t)v.f_frsize;
    if (total_bytes) *total_bytes = (int64_t)v.f_blocks * (int64_t)v.f_frsize;
    return 0;
}

static int hex32(const char *s) {
    if (!s || strlen(s) != 32) return 0;
    for (; *s; s++)
        if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f'))) return 0;
    return 1;
}

int st_marker_check(int rootfd, const char *library_id, const char *role, st_marker *m) {
    char buf[4096];
    size_t n;
    if (m) memset(m, 0, sizeof *m);
    int r = st_read_small(rootfd, ST_MARKER_REL, buf, sizeof buf, &n);
    if (r < 0) return ST_E_OFFLINE;
    sj *v = sj_parse(buf, n);
    const sj *f = sj_get(v, "format"), *ver = sj_get(v, "version"), *lib = sj_get(v, "library_id"),
             *ro = sj_get(v, "role"), *ca = sj_get(v, "created_at");
    int ok = f && f->t == SJ_STR && !strcmp(f->s, "okphotos-root") && ver && ver->t == SJ_NUM &&
             ver->is_int && ver->i == 1 && lib && lib->t == SJ_STR && hex32(lib->s) && ro &&
             ro->t == SJ_STR && strlen(ro->s) < 16;
    if (!ok) { sj_free(v); return ST_E_OFFLINE; }
    if (m) {
        strcpy(m->library_id, lib->s);
        strcpy(m->role, ro->s);
        if (ca && ca->t == SJ_STR && strlen(ca->s) < sizeof m->created_at) strcpy(m->created_at, ca->s);
    }
    int res = 0;
    if ((library_id && *library_id && strcmp(library_id, lib->s)) || (role && strcmp(role, ro->s))) res = ST_E_FOREIGN;
    sj_free(v);
    return res;
}

int st_marker_write(int rootfd, const char *library_id, const char *role) {
    st_marker m;
    int r = st_marker_check(rootfd, library_id, role, &m);
    if (r == 0) return 0;              /* the same marker is already there */
    if (r == ST_E_FOREIGN) return r;   /* never replaces another library's or role's marker */
    int64_t sz;
    if (st_stat(rootfd, ST_MARKER_REL, &sz, NULL) == 0) return ST_E_FOREIGN; /* unreadable marker: refuse */
    if ((r = st_mkdirall(rootfd, ST_MARKER_DIR)) < 0) return r;
    char now[32], tag[20];
    st_fmt_time(time(NULL), now);
    tag[0] = 'x';
    st_random_hex(tag + 1, 4);
    sb b;
    sb_init(&b);
    sb_puts(&b, "{\n  \"format\": \"okphotos-root\",\n  \"version\": 1,\n  \"library_id\": ");
    sb_jstr(&b, library_id);
    sb_puts(&b, ",\n  \"role\": ");
    sb_jstr(&b, role);
    sb_printf(&b, ",\n  \"created_at\": \"%s\"\n}\n", now);
    if (b.oom) { sb_free(&b); return -ENOMEM; }
    r = st_put_mem(rootfd, ST_MARKER_REL, b.p, b.n, tag);
    sb_free(&b);
    return r;
}

const char *st_strerror(int e) {
    switch (e) {
    case ST_E_HASH: return "hash mismatch";
    case ST_E_SHORT: return "short read or write";
    case ST_E_OFFLINE: return "marker missing";
    case ST_E_CANCEL: return "cancelled";
    case ST_E_BADPATH: return "bad path";
    case ST_E_FOREIGN: return "marker of another library or role";
    case ST_E_TYPE: return "not a regular file or directory (symbolic links are refused)";
    case ST_E_RENAME: return "rename failed";
    case -EOPNOTSUPP: return "confined open (openat2) unsupported";
    }
    if (e < 0) return strerror(-e);
    return "ok";
}
