/* go_setup.c - the first start of an okphotosd layout (go_setup.h, native/EXISTING.md "First
 * start on a new STATE"). Mirrors cmd/okphotosd main (PrepareDir, ValidateDirs, Lock),
 * internal/server/config Open (defaults written once), internal/cache Open (kind directories),
 * internal/jobs (STATE/jobs) and internal/backup (STATE/snapshots).
 */
#include "go_setup.h"
#include "go_config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <sys/mount.h>
#else
#include <sys/vfs.h>
#endif
#include <unistd.h>

/* filepath.Abs without resolving anything: relative to the working directory. */
static int abs_of(const char *p, char out[PATH_MAX])
{
    if (p[0] == '/') return snprintf(out, PATH_MAX, "%s", p) < PATH_MAX ? 0 : -1;
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) return -1;
    return snprintf(out, PATH_MAX, "%s/%s", cwd, p) < PATH_MAX ? 0 : -1;
}

/* os.MkdirAll(p, 0o700). */
static int mkdir_all(const char *p)
{
    char b[PATH_MAX];
    if (snprintf(b, sizeof b, "%s", p) >= (int)sizeof b) return errno = ENAMETOOLONG, -1;
    for (char *s = b + 1;; s++) {
        if (*s != '/' && *s != '\0') continue;
        char c = *s;
        *s = '\0';
        if (b[0] && mkdir(b, 0700) != 0 && errno != EEXIST) return -1;
        *s = c;
        if (!c) break;
    }
    struct stat st;
    if (stat(p, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return errno = ENOTDIR, -1;
    return 0;
}

static int exists(const char *p)
{
    struct stat st;
    return lstat(p, &st) == 0 || errno != ENOENT;
}

static int under(const char *p, const char *base)
{
    size_t n = strlen(base);
    if (strcmp(base, "/") == 0) return 1;
    return strncmp(p, base, n) == 0 && (p[n] == '\0' || p[n] == '/');
}

/* What okphotosd's first start may have left in a STATE without config.json (none of it is
 * a library): its lock, the job history, the (empty) restore staging, a config.json write a
 * crash interrupted. */
static int known_entry(int dfd, const char *name)
{
    struct stat st;
    if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return 0;
    if (strcmp(name, "lock") == 0) return S_ISREG(st.st_mode);
    if (strcmp(name, "jobs") == 0 || strcmp(name, "snapshots") == 0) return S_ISDIR(st.st_mode);
    return strncmp(name, ".config.json.tmp-", 17) == 0 && S_ISREG(st.st_mode);
}

/* Refuse a STATE that holds anything but known_entry's (read only). 0, or -1 with err. */
static int scan_state(const char *state, char *err, size_t errcap)
{
    int dfd = open(state, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *d = dfd >= 0 ? fdopendir(dfd) : NULL;
    if (!d) {
        snprintf(err, errcap, "%s: %s", state, strerror(errno));
        if (dfd >= 0) close(dfd);
        return -1;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0 || known_entry(dirfd(d), e->d_name)) continue;
        snprintf(err, errcap,
                 "%s has no config.json but holds %.200s: not an empty or new state directory, and not one okphotosd made; "
                 "refusing to adopt it (give a new or empty --state)",
                 state, e->d_name);
        closedir(d);
        return -1;
    }
    closedir(d);
    return 0;
}

int go_setup(const go_opts *o, int *lockfd, int *created, int *locked, char *err, size_t errcap)
{
    static const char *const kinds[] = {"thumbs", "previews", "originals", "proxies", "embedded", "tmp"};
    char sabs[PATH_MAX], cabs[PATH_MAX], state[PATH_MAX], cache[PATH_MAX], p[PATH_MAX + 32];
    *lockfd = -1;
    *created = *locked = 0;
    err[0] = '\0';
    if (!o->state || !o->state[0]) return 0;
    if (abs_of(o->state, sabs) != 0) {
        snprintf(err, errcap, "state directory %s: %s", o->state, strerror(errno ? errno : ENAMETOOLONG));
        return -1;
    }
    snprintf(p, sizeof p, "%s/config.json", sabs);
    struct stat st;
    if (stat(sabs, &st) == 0 && S_ISDIR(st.st_mode) && exists(p)) return 0; /* served before: go_select checks it */
    if (!o->cache || !o->cache[0]) {
        snprintf(err, errcap,
                 "%s has no config.json: a NEW library is set up only with an explicit --cache DIR as well (the Go defaults are never "
                 "created implicitly)",
                 o->state);
        return -1;
    }
    if (abs_of(o->cache, cabs) != 0) {
        snprintf(err, errcap, "cache directory %s: %s", o->cache, strerror(errno ? errno : ENAMETOOLONG));
        return -1;
    }
    /* config.PrepareDir both, then ValidateDirs (and this daemon's ownership/local-disk rules). */
    /* An existing STATE is looked at before anything is created or locked. */
    if (stat(sabs, &st) == 0 && S_ISDIR(st.st_mode) && scan_state(sabs, err, errcap) != 0) return -1;
    for (char *q = sabs + strlen(sabs); q > sabs + 1 && q[-1] == '/';) *--q = '\0';
    for (char *q = cabs + strlen(cabs); q > cabs + 1 && q[-1] == '/';) *--q = '\0';
    if (under(sabs, cabs) || under(cabs, sabs)) {
        snprintf(err, errcap, "the state directory %s and the cache directory %s must be different and neither may contain the other",
                 sabs, cabs);
        return -1;
    }
    if (mkdir_all(sabs) != 0) {
        snprintf(err, errcap, "state directory %s: %s", sabs, strerror(errno));
        return -1;
    }
    if (go_own_dir("state", sabs, state, err, errcap) != 0) return -1;
    if (mkdir_all(cabs) != 0) {
        snprintf(err, errcap, "cache directory %s: %s", cabs, strerror(errno));
        return -1;
    }
    if (go_own_dir("cache", cabs, cache, err, errcap) != 0) return -1;
    if (under(state, cache) || under(cache, state)) {
        snprintf(err, errcap, "the state directory %s and the cache directory %s must be different and neither may contain the other",
                 state, cache);
        return -1;
    }
    /* config.Lock, then everything else under it. */
    snprintf(p, sizeof p, "%s/lock", state);
    int fd = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        snprintf(err, errcap, "cannot open %s: %s", p, strerror(errno));
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int e = errno;
        close(fd);
        if (e == EWOULDBLOCK || e == EAGAIN) {
            *locked = 1;
            snprintf(err, errcap, "another okphotosd (Go or native) is already running on this state directory (%s)", state);
        } else {
            snprintf(err, errcap, "cannot lock %s: %s", state, strerror(e));
        }
        return -1;
    }
    char pid[32];
    int n = snprintf(pid, sizeof pid, "%ld\n", (long)getpid());
    if (ftruncate(fd, 0) == 0 && pwrite(fd, pid, (size_t)n, 0) < 0) { /* informational, as config.Lock */ }
    snprintf(p, sizeof p, "%s/config.json", state);
    if (exists(p)) { /* okphotosd won the race to the first start: its files, checked under the lock */
        *lockfd = fd;
        return 0;
    }
    if (scan_state(state, err, errcap) != 0) {
        close(fd);
        return -1;
    }
    /* jobs.Open, backup.New, cache.Open (and server's default temp directory). */
    static const char *const sdirs[] = {"jobs", "snapshots"};
    for (size_t i = 0; i < sizeof sdirs / sizeof sdirs[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", state, sdirs[i]);
        if (mkdir(p, 0700) != 0 && errno != EEXIST) goto ioerr;
    }
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", cache, kinds[i]);
        if (mkdir(p, 0700) != 0 && errno != EEXIST) goto ioerr;
    }
    /* config.Open: the defaults, the inbox reserve sized once on STATE. */
    struct statfs sf;
    long long free_b = statfs(state, &sf) == 0 ? (long long)sf.f_bavail * (long long)sf.f_bsize : -1;
    go_file *f = malloc(sizeof *f);
    if (!f) {
        errno = ENOMEM;
        goto ioerr;
    }
    go_file_default(f, free_b);
    snprintf(p, sizeof p, "%s/config.json", state);
    int w = go_config_write_new(p, f, err, errcap);
    free(f);
    if (w != 0) {
        close(fd);
        return -1;
    }
    *created = 1;
    *lockfd = fd;
    return 0;
ioerr:
    snprintf(err, errcap, "cannot create %s: %s", p, strerror(errno));
    close(fd);
    return -1;
}
