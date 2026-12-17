/* plat.h - small OS portability helpers for okphotos-native (Linux and macOS).
 *
 * Linux keeps its existing syscalls and semantics unchanged. macOS uses the equivalent Darwin
 * primitives (renameatx_np RENAME_EXCL, arc4random_buf, O_SEARCH, pthread_cond_timedwait_relative_np,
 * /dev/fd, sysctl hw.memsize, O_CREAT|O_EXCL + immediate unlinkat for anonymous temp files).
 */
#ifndef OKPHOTOS_NATIVE_PLAT_H
#define OKPHOTOS_NATIVE_PLAT_H

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/sysctl.h>
#else
#include <sys/random.h>
#endif

/* struct timespec accessors on struct stat */
#ifdef __APPLE__
#define APP_STAT_MTIM(st) ((st).st_mtimespec)
#define APP_STAT_CTIM(st) ((st).st_ctimespec)
#else
#define APP_STAT_MTIM(st) ((st).st_mtim)
#define APP_STAT_CTIM(st) ((st).st_ctim)
#endif

/* Search-only directory open flag (traverse without requiring read permission on ancestors) */
#ifdef __APPLE__
#define APP_O_SEARCH O_SEARCH
#else
#define APP_O_SEARCH (O_PATH | O_DIRECTORY)
#endif

/* Path format for reopening an already-open file descriptor via okp_open_path */
#ifdef __APPLE__
#define APP_FD_PATH_FMT "/dev/fd/%d"
#else
#define APP_FD_PATH_FMT "/proc/self/fd/%d"
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* Fill buf with n cryptographically strong random bytes. 0 on success, -1 on failure. */
static inline int app_random_bytes(void *buf, size_t n)
{
#ifdef __APPLE__
    arc4random_buf(buf, n);
    return 0;
#else
    unsigned char *p = (unsigned char *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = getrandom(p + got, n - got, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return 0;
#endif
}

/* Exclusive rename: never overwrites an existing target. 0 on success, -1 with errno on failure. */
static inline int app_rename_noreplace(int fromfd, const char *from, int tofd, const char *to)
{
#ifdef __APPLE__
    return renameatx_np(fromfd, from, tofd, to, RENAME_EXCL);
#else
    return renameat2(fromfd, from, tofd, to, RENAME_NOREPLACE);
#endif
}

/* True when errno indicates exclusive rename is unsupported on this filesystem (only for
 * regular-file callers that fall back to linkat + unlinkat, never overwriting). */
static inline int app_rename_noreplace_unsupported(int err)
{
#ifdef __APPLE__
    return err == ENOTSUP || err == EINVAL || err == ENOSYS;
#else
    return err == EINVAL || err == ENOSYS;
#endif
}

/* On macOS, openat(dirfd, name, O_DIRECTORY | O_NOFOLLOW) returns ENOTDIR (not ELOOP) when
 * name is a symbolic link. Normalize that to ELOOP where callers distinguish symlinks. */
static inline int app_openat_dir_errno(int dirfd, const char *name, int err)
{
    if (err == ENOTDIR) {
        struct stat lst;
        if (fstatat(dirfd, name, &lst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(lst.st_mode)) return ELOOP;
    }
    return err;
}

/* Anonymous private read-write temp file in an open directory (unlinked immediately on macOS
 * or when O_TMPFILE is unavailable). Returns fd >= 0, or -errno. */
static inline int app_open_tmpfile_at(int dirfd)
{
    int fd;
#if defined(O_TMPFILE) && !defined(__APPLE__)
    fd = openat(dirfd, ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd >= 0) return fd;
    if (errno != EOPNOTSUPP && errno != EISDIR && errno != EINVAL) return -errno;
#endif
    for (int tries = 0; tries < 16; tries++) {
        unsigned char r[8];
        char nm[40];
        if (app_random_bytes(r, sizeof r) != 0) return -EIO;
        snprintf(nm, sizeof nm, ".okp-tmp-%02x%02x%02x%02x%02x%02x%02x%02x",
                 r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
        fd = openat(dirfd, nm, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            if (unlinkat(dirfd, nm, 0) != 0) {
                int err = errno ? errno : EIO;
                close(fd);
                return -err;
            }
            return fd;
        }
        if (errno != EEXIST) return -errno;
    }
    return -EEXIST;
}

/* Same as app_open_tmpfile_at, opening dir without following a symlink at the final component.
 * Returns fd >= 0, or -1 with errno set. */
static inline int app_open_tmpfile_dir(const char *dir)
{
    int fd;
#if defined(O_TMPFILE) && !defined(__APPLE__)
    fd = open(dir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd >= 0) return fd;
    if (errno != EOPNOTSUPP && errno != EISDIR && errno != EINVAL) return -1;
#endif
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) return -1;
    fd = app_open_tmpfile_at(dfd);
    close(dfd);
    if (fd < 0) {
        errno = -fd;
        return -1;
    }
    return fd;
}

/* Pipe with FD_CLOEXEC and optional O_NONBLOCK. 0 on success, -1 with errno on failure. */
static inline int app_pipe_cloexec(int fds[2], int nonblock)
{
#ifdef __APPLE__
    if (pipe(fds) != 0) return -1;
    for (int i = 0; i < 2; i++) {
        if (fcntl(fds[i], F_SETFD, FD_CLOEXEC) != 0) goto fail;
        if (nonblock) {
            int fl = fcntl(fds[i], F_GETFL);
            if (fl < 0 || fcntl(fds[i], F_SETFL, fl | O_NONBLOCK) != 0) goto fail;
        }
    }
    return 0;
fail:
    {
        int e = errno;
        close(fds[0]);
        close(fds[1]);
        fds[0] = fds[1] = -1;
        errno = e;
        return -1;
    }
#else
    return pipe2(fds, O_CLOEXEC | (nonblock ? O_NONBLOCK : 0));
#endif
}

/* Unix socketpair with FD_CLOEXEC (and SO_NOSIGPIPE on macOS). 0 on success, -1 with errno. */
static inline int app_socketpair_cloexec(int domain, int type, int proto, int sv[2])
{
#ifdef __APPLE__
    if (socketpair(domain, type, proto, sv) != 0) return -1;
    int one = 1;
    for (int i = 0; i < 2; i++) {
        if (fcntl(sv[i], F_SETFD, FD_CLOEXEC) != 0) goto fail;
        (void)setsockopt(sv[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
    return 0;
fail:
    {
        int e = errno;
        close(sv[0]);
        close(sv[1]);
        sv[0] = sv[1] = -1;
        errno = e;
        return -1;
    }
#else
    return socketpair(domain, type | SOCK_CLOEXEC, proto, sv);
#endif
}

/* Physical memory in bytes, or fallback when unknown. */
static inline long long app_phys_mem_bytes(long long fallback)
{
#ifdef __APPLE__
    uint64_t mem = 0;
    size_t len = sizeof mem;
    if (sysctlbyname("hw.memsize", &mem, &len, NULL, 0) == 0 && mem > 0) return (long long)mem;
    return fallback;
#else
    long long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    return pages > 0 && psz > 0 ? pages * psz : fallback;
#endif
}

/* Condition variable using CLOCK_MONOTONIC on Linux and relative monotonic waits on macOS. */
static inline int app_cond_init_mono(pthread_cond_t *cv)
{
#ifdef __APPLE__
    return pthread_cond_init(cv, NULL);
#else
    pthread_condattr_t ca;
    int rc = pthread_condattr_init(&ca);
    if (rc != 0) return rc;
    rc = pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    if (rc != 0) {
        pthread_condattr_destroy(&ca);
        return rc;
    }
    rc = pthread_cond_init(cv, &ca);
    pthread_condattr_destroy(&ca);
    return rc;
#endif
}

/* Timed wait until CLOCK_MONOTONIC deadline. */
static inline int app_cond_timedwait_mono(pthread_cond_t *cv, pthread_mutex_t *mu, const struct timespec *deadline)
{
#ifdef __APPLE__
    struct timespec now, rel;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec > deadline->tv_sec ||
        (now.tv_sec == deadline->tv_sec && now.tv_nsec >= deadline->tv_nsec))
        return ETIMEDOUT;
    rel.tv_sec = deadline->tv_sec - now.tv_sec;
    rel.tv_nsec = deadline->tv_nsec - now.tv_nsec;
    if (rel.tv_nsec < 0) {
        rel.tv_sec--;
        rel.tv_nsec += 1000000000L;
    }
    return pthread_cond_timedwait_relative_np(cv, mu, &rel);
#else
    return pthread_cond_timedwait(cv, mu, deadline);
#endif
}

/* Apple's system libsqlite3 enables SQLITE_FCNTL_PERSIST_WAL by default, retaining -wal/-shm
 * after the last connection closes. Match internal/sqlite/conn.go and Linux SQLite by disabling
 * PERSIST_WAL on read-write connections so SQLite checkpoints and unlinks its own sidecars. */
#ifdef __APPLE__
#define APP_SQLITE_NO_PERSIST_WAL(db)                                                  \
    do {                                                                               \
        int _okp_persist = 0;                                                          \
        (void)sqlite3_file_control((db), NULL, SQLITE_FCNTL_PERSIST_WAL, &_okp_persist); \
    } while (0)
#else
#define APP_SQLITE_NO_PERSIST_WAL(db) ((void)(db))
#endif

#endif /* OKPHOTOS_NATIVE_PLAT_H */
