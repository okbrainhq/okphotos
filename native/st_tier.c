/* st_tier.c - one tier root, local or okdisk:// (st_internal.h "tier root handles").
 *
 * Every operation of the storage engine on a working or picked root goes through these calls.
 * A root is either a local directory, opened confined (st_fs.c: openat2 beneath, no symlink,
 * temp name + fsync + no-replace rename), or an authorized okdisk:// root reached through the
 * OKDisk v1 client (od_client.h), whose server checks this library's marker on every call,
 * stages uploads privately (no `.part` names over OKDisk) and publishes without replacing.
 *
 * Errors are the st_fs.h codes (negative errno, ST_E_*), so callers judge both kinds the same
 * way; od_err values map like fsx.Classify: offline (ErrOffline, ErrStalled, a protocol error,
 * a missing or foreign marker) -> ST_E_OFFLINE, retryable (io, short transfers, timeouts) ->
 * -EIO / ST_E_SHORT / -ETIMEDOUT, permanent (exists, missing, invalid, readonly, corrupt, a
 * failed rename) -> -EEXIST, -ENOENT, ST_E_BADPATH, -EROFS, ST_E_HASH, ST_E_RENAME.
 *
 * No lock is taken here: callers never hold a->mu or a->tier_mu across these calls when the
 * root is an okdisk one (st_tier_remote). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "st_internal.h"
#include "od_client.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int st_od_err(od_client *c, int e) {
    switch ((od_err)e) {
    case OD_OK: return 0;
    case OD_EOFFLINE: case OD_EPROTO: case OD_EMARKER_MISSING: case OD_EFOREIGN: case OD_ESTALLED: return ST_E_OFFLINE;
    case OD_ENOENT: return -ENOENT;
    case OD_EEXIST: return -EEXIST;
    case OD_EBADPATH: return ST_E_BADPATH;
    case OD_ENOTDIR: return ST_E_TYPE;
    case OD_EROFS: return -EROFS;
    case OD_EMISMATCH: return ST_E_HASH;
    case OD_EIO: return -EIO;
    case OD_ERENAME: return ST_E_RENAME;
    case OD_ESHORTWRITE: case OD_ESHORTREAD: return ST_E_SHORT;
    case OD_ETOOLARGE: return -EFBIG;
    case OD_EREMOTE: return -EPROTO;
    case OD_ECANCELED: return ST_E_CANCEL;
    case OD_ETIMEDOUT: return -ETIMEDOUT;
    case OD_ELOCAL: {
        int en = c ? od_last_errno(c) : 0;
        return en > 0 ? -en : -EIO;
    }
    case OD_ESTOPPED: return ST_E_CANCEL;
    case OD_EBUSY: return -EBUSY;
    case OD_ENOMEM: return -ENOMEM;
    case OD_EINVAL: return -EINVAL;
    }
    return -EIO;
}

int st_tier_online(const st_root *r) { return r && r->state == ST_ONLINE && (r->fd >= 0 || r->od); }
int st_tier_remote(const st_root *r) { return r && r->od != NULL; }

#define NEED(r)                                                                                                        \
    do {                                                                                                               \
        if (!st_tier_online(r)) return ST_E_OFFLINE;                                                                   \
    } while (0)

int st_t_mkdirall(const st_root *r, const char *rel) {
    NEED(r);
    if (!rel || !*rel) return 0;
    if (r->od) return st_od_err(r->od, od_mkdir(r->od, rel));
    return st_mkdirall(r->fd, rel);
}

int st_t_stat(const st_root *r, const char *rel, int64_t *size) {
    NEED(r);
    if (r->od) {
        od_stat_t s;
        int e = st_od_err(r->od, od_stat(r->od, rel, &s));
        if (e) return e;
        if (s.is_dir) return ST_E_TYPE; /* fsx.Stat: a directory is not a file */
        if (size) *size = s.size;
        return 0;
    }
    return st_stat(r->fd, rel, size, NULL);
}

int st_t_is_dir(const st_root *r, const char *rel) {
    NEED(r);
    if (r->od) {
        od_stat_t s;
        int e = st_od_err(r->od, od_stat(r->od, rel, &s));
        return e ? e : s.is_dir ? 1 : 0;
    }
    int fd = st_open_dir(r->fd, rel);
    if (fd >= 0) {
        close(fd);
        return 1;
    }
    return fd == -ENOTDIR || fd == ST_E_TYPE ? 0 : fd;
}

/* ---- uploads ---- */

typedef struct up_src {
    int fd;
    st_sha256 h;
    st_cancel_fn cancel;
    void *cu;
} up_src;

static ssize_t up_read(void *arg, void *buf, size_t len) {
    up_src *u = arg;
    if (u->cancel && u->cancel(u->cu)) {
        errno = ECANCELED;
        return -1;
    }
    for (;;) {
        ssize_t n = read(u->fd, buf, len);
        if (n < 0 && errno == EINTR) continue;
        if (n > 0) st_sha256_update(&u->h, buf, (size_t)n);
        return n;
    }
}

int st_t_put_fd(const st_root *r, const char *rel, int srcfd, int64_t size, const char *tag, uint8_t sha[32],
                st_cancel_fn cancel, void *cu) {
    NEED(r);
    if (r->od) {
        /* OKDisk stages the upload privately and publishes it without replacing anything; the
         * bytes sent are hashed here (the server checks the length, the caller the hash). */
        up_src u = {srcfd, {{0}, 0, {0}, 0}, cancel, cu};
        st_sha256_init(&u.h);
        od_err e = od_put_cb(r->od, rel, up_read, &u, size);
        if (e == OD_ELOCAL && od_last_errno(r->od) == ECANCELED) return ST_E_CANCEL;
        int rc = st_od_err(r->od, e);
        if (!rc && sha) st_sha256_final(&u.h, sha);
        return rc;
    }
    return st_put_fd(r->fd, rel, srcfd, size, tag, sha, NULL, cancel, cu);
}

int st_t_put_mem(const st_root *r, const char *rel, const void *buf, size_t n, const char *tag) {
    NEED(r);
    if (r->od) return st_od_err(r->od, od_put_mem(r->od, rel, buf, n));
    return st_put_mem(r->fd, rel, buf, n, tag);
}

/* ---- downloads and hashes ---- */

typedef struct dl_sink {
    int fd; /* -1: discard */
    st_cancel_fn cancel;
    void *cu;
} dl_sink;

static int dl_write(void *arg, const void *data, size_t len) {
    dl_sink *d = arg;
    if (d->cancel && d->cancel(d->cu)) {
        errno = ECANCELED;
        return -1;
    }
    const char *p = data;
    while (d->fd >= 0 && len > 0) {
        ssize_t w = write(d->fd, p, len);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            if (w == 0) errno = EIO;
            return -1;
        }
        p += w;
        len -= (size_t)w;
    }
    return 0;
}

static int od_download(const st_root *r, const char *rel, int fd, uint8_t sha[32], int64_t *n, st_cancel_fn cancel,
                       void *cu) {
    dl_sink d = {fd, cancel, cu};
    int64_t got = 0;
    uint8_t s[32];
    od_err e = od_get_cb(r->od, rel, dl_write, &d, s, &got);
    if (e == OD_ELOCAL && od_last_errno(r->od) == ECANCELED) return ST_E_CANCEL;
    int rc = st_od_err(r->od, e);
    if (rc) return rc;
    if (sha) memcpy(sha, s, 32);
    if (n) *n = got;
    return 0;
}

int st_t_fetch(const st_root *r, const char *rel, uint8_t sha[32], int64_t *n, st_cancel_fn cancel, void *cu) {
    NEED(r);
    if (r->od) return od_download(r, rel, -1, sha, n, cancel, cu);
    return st_fetch(r->fd, rel, sha, n, cancel, cu);
}

int st_t_fetch_fd(const st_root *r, const char *rel, int outfd, uint8_t sha[32], int64_t *n, st_cancel_fn cancel, void *cu) {
    NEED(r);
    if (r->od) return od_download(r, rel, outfd, sha, n, cancel, cu);
    int fd = st_open_file(r->fd, rel);
    if (fd < 0) return fd;
    st_sha256 h;
    st_sha256_init(&h);
    char *buf = malloc(1 << 20);
    int64_t total = 0;
    int rc = buf ? 0 : -ENOMEM;
    while (!rc) {
        if (cancel && cancel(cu)) {
            rc = ST_E_CANCEL;
            break;
        }
        ssize_t k = read(fd, buf, 1 << 20);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) {
            rc = -errno;
            break;
        }
        if (k == 0) break;
        st_sha256_update(&h, buf, (size_t)k);
        dl_sink d = {outfd, NULL, NULL};
        if (dl_write(&d, buf, (size_t)k) != 0) {
            rc = -(errno ? errno : EIO);
            break;
        }
        total += k;
    }
    free(buf);
    close(fd);
    if (rc) return rc;
    if (sha) st_sha256_final(&h, sha);
    if (n) *n = total;
    return 0;
}

int st_t_read_small(const st_root *r, const char *rel, char *buf, size_t cap, size_t *n) {
    NEED(r);
    if (!buf || !cap) return -EINVAL;
    if (r->od) {
        void *data = NULL;
        size_t len = 0;
        int e = st_od_err(r->od, od_get_mem(r->od, rel, cap - 1, &data, &len, NULL));
        if (e) {
            free(data);
            return e;
        }
        if (len) memcpy(buf, data, len);
        buf[len] = 0;
        free(data);
        if (n) *n = len;
        return 0;
    }
    return st_read_small(r->fd, rel, buf, cap, n);
}

int st_t_hash(const st_root *r, const char *rel, uint8_t sha[32], int64_t *n, st_cancel_fn cancel, void *cu) {
    NEED(r);
    if (r->od) {
        /* fsx.Hash: verification of a stored copy reads a fresh server-side hash */
        if (cancel && cancel(cu)) return ST_E_CANCEL;
        uint8_t s[32];
        int64_t size = 0;
        int rc = st_od_err(r->od, od_hash(r->od, rel, s, &size));
        if (rc) return rc;
        if (sha) memcpy(sha, s, 32);
        if (n) *n = size;
        return 0;
    }
    return st_fetch(r->fd, rel, sha, n, cancel, cu);
}

int st_t_open_file(const st_root *r, const char *rel) {
    NEED(r);
    if (r->od) return -ENOTSUP; /* nothing on an okdisk root is opened: fetch it into the cache */
    return st_open_file(r->fd, rel);
}

/* ---- names ---- */

int st_t_rename(const st_root *r, const char *from, const char *to) {
    NEED(r);
    if (r->od) return st_od_err(r->od, od_rename(r->od, from, to));
    return st_rename(r->fd, from, to);
}

int st_t_remove(const st_root *r, const char *rel) {
    NEED(r);
    if (r->od) return st_od_err(r->od, od_remove(r->od, rel));
    return st_remove(r->fd, rel);
}

int st_t_rmdir_empty(const st_root *r, const char *rel) {
    NEED(r);
    if (r->od) {
        od_err e = od_rmdir(r->od, rel);
        return e == OD_OK || e == OD_ENOENT || e == OD_EIO ? 0 : st_od_err(r->od, e); /* "io": not empty */
    }
    return st_rmdir_empty(r->fd, rel);
}

typedef struct wk {
    st_walk_fn fn;
    void *user;
    int rc;
} wk;

static int od_walk_cb(void *arg, const char *rel, int64_t size, int64_t mtime) {
    wk *w = arg;
    w->rc = w->fn(rel, size, (time_t)mtime, w->user);
    return w->rc;
}

int st_t_walk(const st_root *r, const char *rel, int skip_marker, st_walk_fn fn, st_walk_fn bad, void *user) {
    NEED(r);
    if (r->od) {
        /* the server skips .okphotos/ at the top of a whole-root walk (fsx.Walk) */
        wk w = {fn, user, 0};
        od_err e = od_walk(r->od, rel ? rel : "", od_walk_cb, &w);
        if (e == OD_ESTOPPED) return w.rc;
        return st_od_err(r->od, e);
    }
    return st_walk(r->fd, rel ? rel : "", skip_marker, fn, bad, user);
}

int st_t_free_space(const st_root *r, int64_t *free_bytes) {
    NEED(r);
    if (r->od) return -ENOTSUP; /* fsx: FreeSpace is unsupported over OKDisk */
    return st_free_space(r->fd, free_bytes, NULL);
}
