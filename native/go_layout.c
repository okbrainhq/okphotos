/* go_layout.c - the directories of an existing Go okphotosd library, checked read-only
 * (go_layout.h, native/EXISTING.md). Mirrors internal/server/config (paths.go, config.go,
 * settings.go, temp.go, local_linux.go), internal/catalog (migrate.go), internal/fsx (marker.go)
 * and internal/backup (restore.go journal) of the Go daemon.
 */
#include "go_layout.h"
#include "od_client.h"
#include "plat.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <ctype.h>
#include <sys/mount.h>
#else
#include <sys/vfs.h>
#endif
#include <unistd.h>

const char *const go_role_names[GO_ROLES] = {"working", "picked", "backup", "previews"};

#define GO_MAX_CONFIG (1u << 20)
#define GO_MAX_MARKER (64u << 10) /* fsx maxMarkerSize */

/* ---- paths --------------------------------------------------------------------------------- */

static int cpy(char *out, size_t cap, const char *a, const char *b)
{
    size_t na = strcmp(a, "/") == 0 && b ? 0 : strlen(a), nb = b ? strlen(b) + 1 : 0;
    if (na + nb + 1 > cap) return -1;
    memmove(out, a, na);
    if (b) {
        out[na] = '/';
        memcpy(out + na + 1, b, nb - 1);
    }
    out[na + nb] = '\0';
    return 0;
}

#ifndef __APPLE__
static int from_env_home(const char *xdg, const char *home_rel, char *out, size_t cap)
{
    const char *x = getenv(xdg);
    if (x && x[0] == '/') return cpy(out, cap, x, "okphotos");
    const char *home = getenv("HOME");
    if (!home || !home[0]) return -1;
    char tmp[PATH_MAX];
    if (cpy(tmp, sizeof tmp, home, home_rel) != 0) return -1;
    return cpy(out, cap, tmp, "okphotos");
}

int go_default_state(char *out, size_t cap) { return from_env_home("XDG_DATA_HOME", ".local/share", out, cap); }
int go_default_cache(char *out, size_t cap) { return from_env_home("XDG_CACHE_HOME", ".cache", out, cap); }
#else
static int from_home_darwin(const char *home_rel, char *out, size_t cap)
{
    const char *home = getenv("HOME");
    if (!home || !home[0]) return -1;
    char tmp[PATH_MAX];
    if (cpy(tmp, sizeof tmp, home, home_rel) != 0) return -1;
    return cpy(out, cap, tmp, "OKPhotos");
}

int go_default_state(char *out, size_t cap) { return from_home_darwin("Library/Application Support", out, cap); }
int go_default_cache(char *out, size_t cap) { return from_home_darwin("Library/Caches", out, cap); }
#endif

/* filepath.IsAbs(p) && filepath.Clean(p) == p, no NUL (C strings have none). */
static int clean_abs(const char *p)
{
    if (p[0] != '/') return 0;
    if (strcmp(p, "/") == 0) return 1;
    const char *c = p + 1;
    for (;;) {
        const char *s = strchr(c, '/');
        size_t n = s ? (size_t)(s - c) : strlen(c);
        if (n == 0 || (n == 1 && c[0] == '.') || (n == 2 && c[0] == '.' && c[1] == '.')) return 0;
        if (!s) return 1;
        c = s + 1;
    }
}

/* config.canonical: symlinks resolved where the path exists, else for its longest existing
 * prefix (an offline root compares as written below that prefix). */
static void canonical(const char *p, char out[PATH_MAX])
{
    char buf[PATH_MAX];
    if (realpath(p, out)) return;
    snprintf(buf, sizeof buf, "%s", p);
    size_t n = strlen(buf);
    while (n > 1) {
        char *slash = strrchr(buf, '/');
        if (!slash) break;
        size_t keep = (size_t)(slash - buf);
        char head[PATH_MAX];
        snprintf(head, sizeof head, "%.*s", keep ? (int)keep : 1, buf);
        char real[PATH_MAX];
        if (realpath(head, real)) {
            if (snprintf(out, PATH_MAX, "%s%s", strcmp(real, "/") == 0 ? "" : real, p + keep) < PATH_MAX) return;
            break;
        }
        buf[keep ? keep : 1] = '\0';
        n = strlen(buf);
    }
    snprintf(out, PATH_MAX, "%s", p);
}

/* config.within: p is base or below it. */
static int within(const char *p, const char *base)
{
    if (strcmp(p, base) == 0) return 1;
    if (strcmp(base, "/") == 0) return p[0] == '/';
    size_t n = strlen(base);
    return strncmp(p, base, n) == 0 && p[n] == '/';
}

static int is_okdisk(const char *p) { return strncmp(p, "okdisk://", 9) == 0; }

/* config.Nested: two okdisk URIs overlap when both parse (fsx.parseOKDisk), their endpoints
 * (lowercase host or canonical IP, port with 8773 by default) are equal and one decoded share
 * path is the other or a parent of it by whole components (fsx RootPath.Contains); an okdisk
 * URI and a local path never overlap. */
static int nested(const char *a, const char *b)
{
    if (is_okdisk(a) || is_okdisk(b)) {
        od_uri *x = malloc(sizeof *x), *y = malloc(sizeof *y);
        int r = 0;
        if (x && y && od_uri_parse(a, x) == 0 && od_uri_parse(b, y) == 0 && strcmp(x->host, y->host) == 0 &&
            x->port == y->port)
            r = within(x->share, y->share) || within(y->share, x->share);
        free(x);
        free(y);
        return r;
    }
    char ca[PATH_MAX], cb[PATH_MAX];
    canonical(a, ca);
    canonical(b, cb);
#ifdef __APPLE__
    for (char *p = ca; *p; p++) *p = (char)tolower((unsigned char)*p);
    for (char *p = cb; *p; p++) *p = (char)tolower((unsigned char)*p);
#endif
    return within(ca, cb) || within(cb, ca);
}

/* local_linux.go / local_darwin.go remoteFS: network and user-space filesystems are refused for STATE/CACHE/temp. */
static const char *remote_fs(const char *path)
{
#ifdef __APPLE__
    static const char *const remote[] = {
        "nfs", "smbfs", "afpfs", "webdav", "ftp", "macfuse", "osxfuse", "fusefs", "cifs",
    };
    struct statfs st;
    if (statfs(path, &st) != 0) return "unreadable";
    for (size_t i = 0; i < sizeof remote / sizeof remote[0]; i++)
        if (strcmp(st.f_fstypename, remote[i]) == 0) return remote[i];
    if (!(st.f_flags & MNT_LOCAL)) return "remote";
    return NULL;
#else
    static const struct {
        unsigned long magic;
        const char *name;
    } fs[] = {
        {0x6969, "nfs"},       {0x517B, "smb"},     {0xFF534D42, "cifs"},  {0xFE534D42, "smb2"},
        {0x73757245, "coda"},  {0x5346414F, "afs"}, {0x6B414653, "kafs"},  {0x01021997, "9p"},
        {0x65735546, "fuse"},  {0x00C36400, "ceph"}, {0x564C, "ncp"},      {0x0BD00BD0, "lustre"},
        {0x01161970, "gfs2"},  {0x7461636F, "ocfs2"},
    };
    struct statfs st;
    if (statfs(path, &st) != 0) return "unreadable";
    for (size_t i = 0; i < sizeof fs / sizeof fs[0]; i++)
        if ((unsigned long)(unsigned int)st.f_type == fs[i].magic) return fs[i].name;
    return NULL;
#endif
}

/* An existing directory owned by us that others cannot write (okphotosd makes them 0700). */
int go_own_dir(const char *what, const char *arg, char real[PATH_MAX], char *err, size_t errcap)
{
    struct stat st;
    if (!realpath(arg, real)) {
        if (errno == ENOENT)
            snprintf(err, errcap, "%s directory %s does not exist (a new library needs explicit --state and --cache)", what, arg);
        else
            snprintf(err, errcap, "%s directory %s: %s", what, arg, strerror(errno));
        return -1;
    }
    if (stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err, errcap, "%s directory %s is not a directory", what, real);
        return -1;
    }
    if (st.st_uid != geteuid() || (st.st_mode & 022)) {
        snprintf(err, errcap, "%s directory %s must be owned by this user and not writable by others (mode %03o)", what, real,
                 (unsigned)(st.st_mode & 0777));
        return -1;
    }
    const char *r = remote_fs(real);
    if (r) {
        snprintf(err, errcap, "the %s directory must be on a local disk: %s is on a %s filesystem", what, real, r);
        return -1;
    }
    return 0;
}

/* A regular file of ours (no symlink), in a directory of ours. */
static int own_file(const char *path, const char *hint, char *err, size_t errcap)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        snprintf(err, errcap, "%s: %s%s", path, strerror(errno), errno == ENOENT ? hint : "");
        return -1;
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 022)) {
        snprintf(err, errcap, "%s is not a regular file of this user (or is writable by others)", path);
        return -1;
    }
    return 0;
}

int go_select(const go_opts *o, go_layout *L, char *err, size_t errcap)
{
    char def[PATH_MAX];
    const char *s = o->state, *c = o->cache, *e;
    memset(L, 0, sizeof *L);
    if (!s || !s[0]) {
        if ((e = getenv(GO_ENV_STATE)) && e[0]) s = e;
        else if (go_default_state(def, sizeof def) == 0) s = def;
        else {
            snprintf(err, errcap, "no state directory: HOME is not set");
            return -1;
        }
    }
    if (go_own_dir("state", s, L->state, err, errcap) != 0) return -1;
    if (!c || !c[0]) {
        if ((e = getenv(GO_ENV_CACHE)) && e[0]) c = e;
        else if (go_default_cache(def, sizeof def) == 0) c = def;
        else {
            snprintf(err, errcap, "no cache directory: HOME is not set");
            return -1;
        }
    }
    if (go_own_dir("cache", c, L->cache, err, errcap) != 0) return -1;
    if (within(L->state, L->cache) || within(L->cache, L->state)) {
        snprintf(err, errcap, "the state directory %s and the cache directory %s must be different and neither may contain the other",
                 L->state, L->cache);
        return -1;
    }
    if (cpy(L->config, sizeof L->config, L->state, "config.json") || cpy(L->lock, sizeof L->lock, L->state, "lock") ||
        cpy(L->catalog, sizeof L->catalog, L->state, "catalog/okphotos.db") ||
        cpy(L->inbox, sizeof L->inbox, L->state, "inbox") || cpy(L->snapshots, sizeof L->snapshots, L->state, "snapshots")) {
        snprintf(err, errcap, "state directory path too long");
        return -1;
    }
    static const char hint[] = " (not a state directory that okphotosd has served; start okphotosd once with it)";
    if (own_file(L->config, hint, err, errcap) || own_file(L->lock, hint, err, errcap)) return -1;
    /* libraryapi.OpenLibrary: no catalog file = no library yet. Anything else left in
     * STATE/catalog (a WAL without its database, a half-made file) is not guessed at. */
    struct stat cst;
    if (lstat(L->catalog, &cst) != 0 && errno == ENOENT) {
        char dir[PATH_MAX];
        if (cpy(dir, sizeof dir, L->state, "catalog") != 0) return -1;
        DIR *d = opendir(dir);
        if (!d && errno != ENOENT) {
            snprintf(err, errcap, "%s: %s", dir, strerror(errno));
            return -1;
        }
        struct dirent *de;
        while (d && (de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            /* A lost catalog: the rebuild's own directory (storageapi RebuildDir: a candidate is
             * only ever installed on request) and the previous catalogs a restore or a rebuild
             * kept (okphotos.db.replaced-<stamp>, never opened) are not a catalog. */
            struct stat est;
            char ep[PATH_MAX + 300];
            snprintf(ep, sizeof ep, "%s/%.255s", dir, de->d_name);
            if (lstat(ep, &est) == 0 && ((strcmp(de->d_name, "rebuild") == 0 && S_ISDIR(est.st_mode)) ||
                                         (strncmp(de->d_name, "okphotos.db.replaced-", 21) == 0 && S_ISREG(est.st_mode))))
                continue;
            snprintf(err, errcap, "%s has no okphotos.db but holds %.200s; not served (okphotosd's files are not guessed at)", dir,
                     de->d_name);
            closedir(d);
            return -1;
        }
        if (d) closedir(d);
        L->no_library = 1;
        return 0;
    }
    if (own_file(L->catalog, "", err, errcap)) return -1;
    return 0;
}

/* ---- config.json ----------------------------------------------------------------------------- */

static int read_fd(int fd, const char *path, size_t max, char **out, char *err, size_t errcap);

static int read_small(const char *path, size_t max, char **out, char *err, size_t errcap)
{
    *out = NULL;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, errcap, "%s: %s", path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 022)) {
        close(fd);
        snprintf(err, errcap, "%s is not a regular file of this user (or is writable by others)", path);
        return -1;
    }
    return read_fd(fd, path, max, out, err, errcap);
}

/* Reads and closes fd (a regular file of at most max bytes, no NUL) into *out. */
static int read_fd(int fd, const char *path, size_t max, char **out, char *err, size_t errcap)
{
    *out = NULL;
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (size_t)st.st_size > max) {
        snprintf(err, errcap, "%s: %s", path, fd < 0 ? strerror(errno) : "not a regular file of a sensible size");
        if (fd >= 0) close(fd);
        return -1;
    }
    char *buf = malloc((size_t)st.st_size + 1);
    size_t got = 0;
    while (buf && got < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (!buf || got != (size_t)st.st_size) {
        free(buf);
        snprintf(err, errcap, "%s: cannot read", path);
        return -1;
    }
    buf[got] = '\0';
    if (strlen(buf) != got) {
        free(buf);
        snprintf(err, errcap, "%s: contains a NUL byte", path);
        return -1;
    }
    *out = buf;
    return 0;
}

/* One value of config.json: path, allowed json_type()s ("|"-separated), and its rule. */
typedef struct cfg_spec {
    const char *path, *types;
    long long lo, hi;     /* integers: range (lo > hi: no range) */
    const char *oneof;    /* text: "|a|b|" */
    int clock;            /* text: HH:MM */
    int optional;         /* may be absent (pointer with omitempty) */
} cfg_spec;

#define NR 1, 0
static const cfg_spec cfg_specs[] = {
    {"$.version", "integer", 1, 1, NULL, 0, 0},
    {"$.roots", "object", NR, NULL, 0, 0},
    {"$.roots.working", "text|null", NR, NULL, 0, 0},
    {"$.roots.picked", "text|null", NR, NULL, 0, 0},
    {"$.roots.backup", "text|null", NR, NULL, 0, 0},
    {"$.roots.previews", "text|null", NR, NULL, 0, 1},
    {"$.temp_dir", "text|null", NR, NULL, 0, 1},
    {"$.settings", "object", NR, NULL, 0, 0},
    {"$.settings.apply", "object", NR, NULL, 0, 0},
    {"$.settings.apply.policy", "text", NR, "|manual|scheduled|idle|", 0, 0},
    {"$.settings.apply.at", "text", NR, NULL, 1, 0},
    {"$.settings.apply.idle_minutes", "integer", 1, 1440, NULL, 0, 0},
    {"$.settings.auto_demote", "true|false", NR, NULL, 0, 0},
    {"$.settings.verify", "text", NR, "|hash|size|", 0, 0},
    {"$.settings.transfers_per_root", "integer", 1, 8, NULL, 0, 0},
    {"$.settings.watchdog_seconds", "integer", 5, 600, NULL, 0, 0},
    {"$.settings.cache", "object", NR, NULL, 0, 0},
    {"$.settings.cache.originals_cap_bytes", "integer", 0, 0x7fffffffffffffffLL, NULL, 0, 0},
    {"$.settings.cache.previews_cap_bytes", "integer", 0, 0x7fffffffffffffffLL, NULL, 0, 0},
    {"$.settings.cache.embedded_cap_bytes", "integer", 0, 0x7fffffffffffffffLL, NULL, 0, 0},
    {"$.settings.cache.proxies_cap_bytes", "integer", 0, 0x7fffffffffffffffLL, NULL, 0, 0},
    {"$.settings.cache.inbox_min_free_bytes", "integer", 1LL << 30, 0x7fffffffffffffffLL, NULL, 0, 0},
    {"$.settings.backup", "object", NR, NULL, 0, 0},
    {"$.settings.backup.schedule", "object", NR, NULL, 0, 0},
    {"$.settings.backup.schedule.mode", "text", NR, "|daily|interval|off|", 0, 0},
    {"$.settings.backup.schedule.at", "text", NR, NULL, 1, 0},
    {"$.settings.backup.schedule.interval_minutes", "integer|null", 15, 10080, NULL, 0, 0},
    {"$.settings.backup.schedule.after_apply", "true|false", NR, NULL, 0, 0},
    {"$.settings.backup.retention", "object", NR, NULL, 0, 0},
    {"$.settings.backup.retention.daily", "integer", 1, 365, NULL, 0, 0},
    {"$.settings.backup.retention.weekly", "integer", 0, 520, NULL, 0, 0},
    {"$.settings.backup.retention.monthly", "integer", 0, 1200, NULL, 0, 0},
    {"$.settings.deep_verify", "object", NR, NULL, 0, 0},
    {"$.settings.deep_verify.mode", "text", NR, "|off|nightly|", 0, 0},
    {"$.settings.deep_verify.at", "text", NR, NULL, 1, 0},
    {"$.settings.deep_verify.slice_minutes", "integer", 5, 600, NULL, 0, 0},
};
#undef NR

static int hhmm(const char *s)
{
    return strlen(s) == 5 && s[2] == ':' && ((s[0] >= '0' && s[0] <= '1' && s[1] >= '0' && s[1] <= '9') ||
                                             (s[0] == '2' && s[1] >= '0' && s[1] <= '3')) &&
           s[3] >= '0' && s[3] <= '5' && s[4] >= '0' && s[4] <= '9';
}

static int type_in(const char *t, const char *types)
{
    size_t n = strlen(t);
    for (const char *p = types; p;) {
        const char *bar = strchr(p, '|');
        size_t m = bar ? (size_t)(bar - p) : strlen(p);
        if (m == n && strncmp(p, t, n) == 0) return 1;
        p = bar ? bar + 1 : NULL;
    }
    return 0;
}

static int sql_text(sqlite3 *db, const char *sql, const char *p1, const char *p2, char *out, size_t cap, int *isnull)
{
    sqlite3_stmt *st = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(st, 1, p1, -1, SQLITE_STATIC);
    if (p2) sqlite3_bind_text(st, 2, p2, -1, SQLITE_STATIC);
    int s = sqlite3_step(st);
    if (s == SQLITE_ROW) {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        if (isnull) *isnull = t == NULL;
        if (snprintf(out, cap, "%s", t ? t : "") < (int)cap) rc = 0;
    } else if (s == SQLITE_DONE) {
        if (isnull) *isnull = 1;
        out[0] = '\0';
        rc = 0;
    }
    sqlite3_finalize(st);
    return rc;
}

static int check_temp_path(const go_layout *L, const char *p, char *err, size_t errcap)
{
    static const char *const state_subs[] = {"catalog", "jobs", "inbox", "snapshots"};
    static const char *const cache_subs[] = {"thumbs", "previews", "embedded", "originals", "proxies"};
    if (!p[0] || is_okdisk(p) || !clean_abs(p)) {
        snprintf(err, errcap, "temp_dir must be a clean absolute local path: %s", p);
        return -1;
    }
    char cp[PATH_MAX], cd[PATH_MAX], sub[PATH_MAX];
    canonical(p, cp);
    canonical(L->state, cd);
    if (within(cd, cp)) goto inside;
    canonical(L->cache, cd);
    if (within(cd, cp)) goto inside;
    for (size_t i = 0; i < 4; i++)
        if (cpy(sub, sizeof sub, L->state, state_subs[i]) == 0 && nested(p, sub)) goto inside;
    for (size_t i = 0; i < 5; i++)
        if (cpy(sub, sizeof sub, L->cache, cache_subs[i]) == 0 && nested(p, sub)) goto inside;
    for (int r = 0; r < GO_ROLES; r++)
        if (L->roots[r].state != GO_ROOT_UNSET && nested(p, L->roots[r].path)) {
            snprintf(err, errcap, "temp_dir %s must not overlap the %s storage root %s", p, go_role_names[r], L->roots[r].path);
            return -1;
        }
    return 0;
inside:
    snprintf(err, errcap, "temp_dir %s must not equal, contain or overlap the state or cache directory or their data", p);
    return -1;
}

/* The checks of go_read_config on the text raw: L's roots are set from it, *have_cfgtemp and
 * cfgtemp from temp_dir; param (may be NULL) gets the config.json path of a bad value
 * ("settings.apply.at", "roots.working", "temp_dir", ...) or "". 0 or -1 with err. */
static int check_text(go_layout *L, const char *raw, char cfgtemp[PATH_MAX], int *have_cfgtemp, char *param, size_t pcap,
                      char *err, size_t errcap)
{
    char *paths = NULL, v[PATH_MAX], t[32];
    sqlite3 *db = NULL;
    int rc = -1, isnull = 1;
    if (param && pcap) param[0] = '\0';
#define PARAM(x) do { if (param && pcap) snprintf(param, pcap, "%s", (x)); } while (0)
    *have_cfgtemp = 0;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK) {
        snprintf(err, errcap, "out of memory");
        goto done;
    }
    if (sql_text(db, "SELECT CASE WHEN json_valid(?1) AND json_type(?1) = 'object' THEN 'ok' END", raw, NULL, t, sizeof t, NULL) ||
        strcmp(t, "ok") != 0) {
        snprintf(err, errcap, "%s: not a valid config file (not one JSON object)", L->config);
        goto done;
    }
    if (sql_text(db, "SELECT 'dup' FROM json_tree(?1) WHERE key IS NOT NULL GROUP BY parent, key HAVING count(*) > 1 LIMIT 1",
                 raw, NULL, t, sizeof t, NULL) ||
        strcmp(t, "dup") == 0) {
        snprintf(err, errcap, "%s: not a valid config file (a key appears twice)", L->config);
        goto done;
    }
    /* encoding/json into Go's int/int64 fields and strings: an integer that does not fit int64
     * (SQLite keeps json_type 'integer' but gives a REAL) and a string with an escaped NUL
     * (\u0000: refused by every rule of config.Validate; SQLite would cut the C string there)
     * are refused, never clamped or truncated. */
    if (sql_text(db, "SELECT fullkey FROM json_tree(?1) WHERE (type = 'integer' AND typeof(value) <> 'integer')"
                     " OR (type = 'text' AND instr(CAST(value AS BLOB), x'00') > 0) LIMIT 1",
                 raw, NULL, v, sizeof v, &isnull) != 0)
        goto bad;
    if (!isnull) {
        char k[PATH_MAX];
        size_t o2 = 0;
        for (const char *c = v[0] == '$' && v[1] == '.' ? v + 2 : v; *c && o2 + 1 < sizeof k; c++)
            if (*c != '"') k[o2++] = *c;
        k[o2] = '\0';
        PARAM(k);
        snprintf(err, errcap, "%s: %s is not a valid value (an integer outside int64 or a string with a NUL character)",
                 L->config, k);
        goto done;
    }
    size_t pl = 2;
    for (size_t i = 0; i < sizeof cfg_specs / sizeof cfg_specs[0]; i++) pl += strlen(cfg_specs[i].path) + 3;
    paths = malloc(pl);
    if (!paths) goto done;
    size_t o = 0;
    paths[o++] = '[';
    for (size_t i = 0; i < sizeof cfg_specs / sizeof cfg_specs[0]; i++)
        o += (size_t)sprintf(paths + o, "%s\"%s\"", i ? "," : "", cfg_specs[i].path);
    paths[o++] = ']';
    paths[o] = '\0';
    /* Every node of the file must be one of the known paths: as many nodes as known paths that
     * are present (json_tree quotes some keys in fullkey, so the count decides; the name is only
     * for the message). */
    char nodes[32], known[32];
    if (sql_text(db, "SELECT count(*) FROM json_tree(?1) WHERE fullkey <> '$'", raw, NULL, nodes, sizeof nodes, NULL) != 0 ||
        sql_text(db, "SELECT count(*) FROM json_each(?2) p WHERE json_type(?1, p.value) IS NOT NULL", raw, paths, known,
                 sizeof known, NULL) != 0) {
        snprintf(err, errcap, "%s: cannot check its keys", L->config);
        goto done;
    }
    if (strcmp(nodes, known) != 0) {
        if (sql_text(db, "SELECT t.fullkey FROM json_tree(?1) t WHERE t.fullkey <> '$'"
                         " AND replace(t.fullkey, '\"', '') NOT IN (SELECT value FROM json_each(?2)) LIMIT 1",
                     raw, paths, v, sizeof v, &isnull) != 0 || isnull)
            v[0] = '\0';
        snprintf(err, errcap, "%s: not a valid config file: unknown or misplaced key %s (written by a newer okphotosd?)", L->config,
                 v[0] ? v : "(a key this daemon does not know)");
        goto done;
    }
    char mode[16] = "";
    for (size_t i = 0; i < sizeof cfg_specs / sizeof cfg_specs[0]; i++) {
        const cfg_spec *s = &cfg_specs[i];
        if (sql_text(db, "SELECT json_type(?1, ?2)", raw, s->path, t, sizeof t, &isnull) != 0) goto bad;
        if (isnull) {
            if (s->optional) continue;
            PARAM(s->path + 2);
            snprintf(err, errcap, "%s: %s is missing", L->config, s->path + 2);
            goto done;
        }
        if (!type_in(t, s->types)) {
            PARAM(s->path + 2);
            snprintf(err, errcap, "%s: %s has the wrong type (%s)", L->config, s->path + 2, t);
            goto done;
        }
        if (strcmp(t, "integer") == 0 && s->lo <= s->hi) {
            if (sql_text(db, "SELECT json_extract(?1, ?2)", raw, s->path, v, sizeof v, NULL) != 0) goto bad;
            long long x = strtoll(v, NULL, 10);
            if (x < s->lo || x > s->hi) {
                PARAM(s->path + 2);
                snprintf(err, errcap, "%s: %s must be from %lld to %lld", L->config, s->path + 2, s->lo, s->hi);
                goto done;
            }
        }
        if (strcmp(t, "text") == 0) {
            if (sql_text(db, "SELECT json_extract(?1, ?2)", raw, s->path, v, sizeof v, NULL) != 0) goto bad;
            if (s->clock && !hhmm(v)) {
                PARAM(s->path + 2);
                snprintf(err, errcap, "%s: %s must be a time of day as HH:MM", L->config, s->path + 2);
                goto done;
            }
            if (s->oneof) {
                char needle[64];
                if (snprintf(needle, sizeof needle, "|%s|", v) >= (int)sizeof needle || !v[0] || !strstr(s->oneof, needle)) {
                    PARAM(s->path + 2);
                    snprintf(err, errcap, "%s: %s must be one of %s", L->config, s->path + 2, s->oneof);
                    goto done;
                }
            }
            if (strcmp(s->path, "$.settings.backup.schedule.mode") == 0) snprintf(mode, sizeof mode, "%s", v);
        }
    }
    if (sql_text(db, "SELECT json_type(?1, '$.settings.backup.schedule.interval_minutes')", raw, NULL, t, sizeof t, NULL) != 0)
        goto bad;
    if (strcmp(mode, "interval") == 0 && strcmp(t, "integer") != 0) {
        PARAM("settings.backup.schedule.interval_minutes");
        snprintf(err, errcap, "%s: settings.backup.schedule.interval_minutes is required when backup.schedule.mode is interval",
                 L->config);
        goto done;
    }
    /* Roots: config.ValidateRoots. */
    for (int r = 0; r < GO_ROLES; r++) {
        char path[64];
        snprintf(path, sizeof path, "$.roots.%s", go_role_names[r]);
        go_root *gr = &L->roots[r];
        if (sql_text(db, "SELECT json_extract(?1, ?2)", raw, path, gr->path, sizeof gr->path, &isnull) != 0) goto bad;
        if (isnull) {
            gr->state = GO_ROOT_UNSET;
            continue;
        }
        if (!gr->path[0] || (!is_okdisk(gr->path) && !clean_abs(gr->path)) || (is_okdisk(gr->path) && od_uri_parse(gr->path, NULL) != 0)) {
            PARAM(path + 2);
            snprintf(err, errcap, "%s: roots.%s: the %s root must be a clean absolute path or an okdisk://host/Share URI: %s",
                     L->config, go_role_names[r], go_role_names[r], gr->path);
            goto done;
        }
        if (is_okdisk(gr->path) || r == GO_BACKUP || r == GO_PREVIEWS) {
            gr->state = GO_ROOT_UNSUPPORTED;
            snprintf(gr->why, sizeof gr->why, "%s", is_okdisk(gr->path) ? "okdisk:// roots are not opened by the native daemon"
                                                                        : "the native daemon does not open this role");
        } else {
            gr->state = GO_ROOT_OFFLINE;
            snprintf(gr->why, sizeof gr->why, "not checked yet");
        }
    }
    for (int a = 0; a < GO_ROLES; a++)
        for (int b = a + 1; b < GO_ROLES; b++)
            if (L->roots[a].state != GO_ROOT_UNSET && L->roots[b].state != GO_ROOT_UNSET &&
                nested(L->roots[a].path, L->roots[b].path)) {
                PARAM(go_role_names[b]);
                snprintf(err, errcap, "%s: roots.%s: the %s root %s and the %s root %s must be different and neither may contain the other",
                         L->config, go_role_names[b], go_role_names[a], L->roots[a].path, go_role_names[b], L->roots[b].path);
                goto done;
            }
    for (int r = 0; r < GO_ROLES; r++)
        if (L->roots[r].state != GO_ROOT_UNSET && (nested(L->roots[r].path, L->state) || nested(L->roots[r].path, L->cache))) {
            PARAM(go_role_names[r]);
            snprintf(err, errcap, "%s: roots.%s: the %s root %s and the state or cache directory must not contain each other",
                     L->config, go_role_names[r], go_role_names[r], L->roots[r].path);
            goto done;
        }
    if (sql_text(db, "SELECT json_extract(?1, '$.temp_dir')", raw, NULL, cfgtemp, PATH_MAX, &isnull) != 0) goto bad;
    *have_cfgtemp = !isnull;
    if (*have_cfgtemp && check_temp_path(L, cfgtemp, err, errcap) != 0) {
        PARAM("temp_dir");
        goto done;
    }
    rc = 0;
    goto done;
bad:
    snprintf(err, errcap, "%s: cannot read it (SQLite JSON: %s)", L->config, db ? sqlite3_errmsg(db) : "?");
done:
#undef PARAM
    sqlite3_close(db);
    free(paths);
    return rc;
}

int go_read_config(go_layout *L, char *err, size_t errcap)
{
    char *raw = NULL, cfgtemp[PATH_MAX];
    int have_cfgtemp = 0;
    if (read_small(L->config, GO_MAX_CONFIG, &raw, err, errcap) != 0) return -1;
    int rc = check_text(L, raw, cfgtemp, &have_cfgtemp, NULL, 0, err, errcap);
    if (rc == 0) {
        /* The temp directory: --temp / OKPHOTOS_TEMP (go_opts handled by the caller through the
         * environment variable below), config.json temp_dir, CACHE/tmp. */
        if (have_cfgtemp && !L->temp_source) {
            snprintf(L->temp, sizeof L->temp, "%s", cfgtemp);
            L->temp_source = "config";
        }
        if (!L->temp_source) {
            cpy(L->temp, sizeof L->temp, L->cache, "tmp");
            L->temp_source = "default";
        }
    }
    free(raw);
    return rc;
}

int go_config_text(const go_layout *L, char **raw, char *err, size_t errcap)
{
    return read_small(L->config, GO_MAX_CONFIG, raw, err, errcap);
}

int go_config_validate(const go_layout *L, const char *raw, char *param, size_t pcap, char *err, size_t errcap)
{
    go_layout *C = malloc(sizeof *C);
    char *cfgtemp = malloc(PATH_MAX);
    int have = 0, rc = -1;
    if (!C || !cfgtemp) {
        snprintf(err, errcap, "out of memory");
    } else {
        *C = *L;
        rc = check_text(C, raw, cfgtemp, &have, param, pcap, err, errcap);
        /* fsx.CheckRoots: the temp directory in use must not overlap a root either. */
        for (int r = 0; rc == 0 && r < GO_ROLES; r++)
            if (C->roots[r].state != GO_ROOT_UNSET && !is_okdisk(C->roots[r].path) && nested(C->roots[r].path, L->temp)) {
                if (param && pcap) snprintf(param, pcap, "%s", go_role_names[r]);
                snprintf(err, errcap, "the %s root %s and the temp directory %s must not contain each other", go_role_names[r],
                         C->roots[r].path, L->temp);
                rc = -1;
            }
    }
    free(C);
    free(cfgtemp);
    return rc;
}

int go_temp_check(const char *p, char *why, size_t cap)
{
    struct stat st;
    if (!p || !p[0]) {
        snprintf(why, cap, "empty path");
        return -1;
    }
    if (stat(p, &st) != 0) {
        if (errno == ENOENT) snprintf(why, cap, "%s does not exist", p);
        else snprintf(why, cap, "cannot access %s: %s", p, strerror(errno));
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        snprintf(why, cap, "%s is not a directory", p);
        return -1;
    }
    const char *r = remote_fs(p);
    if (r) {
        if (strcmp(r, "unreadable") == 0) snprintf(why, cap, "temp directory must be on a local disk: %s: %s", p, strerror(errno));
        else snprintf(why, cap, "temp directory must be on a local disk: %s is on a %s filesystem", p, r);
        return -1;
    }
    char probe[PATH_MAX];
    if (snprintf(probe, sizeof probe, "%s/.tmp-check-XXXXXX", p) >= (int)sizeof probe) {
        snprintf(why, cap, "%s: path too long", p);
        return -1;
    }
    int fd = mkstemp(probe);
    if (fd < 0) {
        snprintf(why, cap, "%s is not writable: %s", p, strerror(errno));
        return -1;
    }
    close(fd);
    unlink(probe);
    return 0;
}

int go_temp_override(go_layout *L, const char *cli, char *err, size_t errcap)
{
    const char *e = getenv(GO_ENV_TEMP), *p = cli && cli[0] ? cli : (e && e[0] ? e : NULL);
    if (!p) return 0;
    char real[PATH_MAX], why[PATH_MAX + 128];
    if (!realpath(p, real)) {
        snprintf(err, errcap, "temp directory %s: %s (it must exist; nothing is created)", p, strerror(errno));
        return -1;
    }
    if (go_temp_check(real, why, sizeof why) != 0) {
        snprintf(err, errcap, "temp directory: %s (it must be an existing writable directory on a local disk; nothing is created)", why);
        return -1;
    }
    snprintf(L->temp, sizeof L->temp, "%s", real);
    L->temp_source = cli && cli[0] ? "cli" : "env";
    return 0;
}

int go_temp_finish(go_layout *L, char *err, size_t errcap)
{
    if (strcmp(L->temp_source, "default") != 0 && check_temp_path(L, L->temp, err, errcap) != 0) return -1;
    /* server.RefreshTempDir: a config.json temp_dir that is missing, not a directory, not local or
     * not writable is not used (and never created); the default CACHE/tmp serves instead. */
    L->temp_fallback[0] = '\0';
    if (strcmp(L->temp_source, "config") == 0 && go_temp_check(L->temp, L->temp_fallback, sizeof L->temp_fallback) != 0) {
        if (!L->temp_fallback[0]) snprintf(L->temp_fallback, sizeof L->temp_fallback, "%s is unavailable", L->temp);
        cpy(L->temp, sizeof L->temp, L->cache, "tmp");
        L->temp_source = "default";
    }
    struct stat st;
    if (stat(L->temp, &st) == 0) {
        if (!S_ISDIR(st.st_mode)) {
            snprintf(err, errcap, "temp directory %s is not a directory", L->temp);
            return -1;
        }
        L->temp_exists = 1;
    } else if (errno != ENOENT) {
        snprintf(err, errcap, "temp directory %s: %s", L->temp, strerror(errno));
        return -1;
    }
    return 0;
}

/* ---- pending work of okphotosd ----------------------------------------------------------- */

int go_check_pending(const go_layout *L, char *err, size_t errcap)
{
    char j[PATH_MAX];
    struct stat st;
    if (cpy(j, sizeof j, L->snapshots, "restore.json") != 0) return -1;
    if (lstat(j, &st) == 0) {
        snprintf(err, errcap, "%s: okphotosd was interrupted during a restore; start okphotosd to complete or undo it first", j);
        return -1;
    }
    if (errno != ENOENT) {
        snprintf(err, errcap, "%s: %s", j, strerror(errno));
        return -1;
    }
    return 0;
}

/* ---- lock ------------------------------------------------------------------------------------ */

int go_lock(const go_layout *L, char *err, size_t errcap, int *locked)
{
    *locked = 0;
    int fd = open(L->lock, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, errcap, "cannot open %s: %s", L->lock, strerror(errno));
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int e = errno;
        close(fd);
        if (e == EWOULDBLOCK || e == EAGAIN) {
            *locked = 1;
            snprintf(err, errcap, "another okphotosd (Go or native) is already running on this state directory (%s)", L->state);
        } else {
            snprintf(err, errcap, "cannot lock %s: %s", L->state, strerror(e));
        }
        return -1;
    }
    char pid[32];
    int n = snprintf(pid, sizeof pid, "%ld\n", (long)getpid());
    if (ftruncate(fd, 0) == 0 && pwrite(fd, pid, (size_t)n, 0) < 0) { /* informational, as config.Lock */ }
    return fd;
}

/* ---- the catalog ----------------------------------------------------------------------------- */

sqlite3 *go_catalog_open(go_layout *L, int count, const char *(*sha_of)(int version), int *schema, char *err, size_t errcap)
{
    unsigned char h[100];
    int fd = open(L->catalog, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    ssize_t n = fd >= 0 ? pread(fd, h, sizeof h, 0) : -1;
    if (fd >= 0) close(fd);
    if (n != (ssize_t)sizeof h || memcmp(h, "SQLite format 3", 16) != 0) {
        snprintf(err, errcap, "%s is not an SQLite database", L->catalog);
        return NULL;
    }
    if (h[18] != 2 || h[19] != 2) {
        snprintf(err, errcap, "%s is not in WAL mode (okphotosd always leaves it so); refusing to change it", L->catalog);
        return NULL;
    }
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_open_v2(L->catalog, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW, NULL) != SQLITE_OK) {
        snprintf(err, errcap, "cannot open %s: %s", L->catalog, db ? sqlite3_errmsg(db) : "out of memory");
        goto fail;
    }
    APP_SQLITE_NO_PERSIST_WAL(db);
    sqlite3_extended_result_codes(db, 1);
    sqlite3_busy_timeout(db, 5000);
    char v[256];
    int isnull;
    if (sql_text(db, "PRAGMA journal_mode", "", NULL, v, sizeof v, NULL) != 0 || strcmp(v, "wal") != 0) {
        snprintf(err, errcap, "%s: journal mode is %s, not wal", L->catalog, v[0] ? v : sqlite3_errmsg(db));
        goto fail;
    }
    if (sqlite3_exec(db, "BEGIN", NULL, NULL, NULL) != SQLITE_OK) goto sqlerr;
    if (sql_text(db, "PRAGMA quick_check(1)", "", NULL, v, sizeof v, NULL) != 0 || strcmp(v, "ok") != 0) {
        snprintf(err, errcap, "%s is damaged (quick_check: %s); not opening it", L->catalog, v[0] ? v : sqlite3_errmsg(db));
        goto rollback;
    }
    if (sql_text(db, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'schema_migrations'", "", NULL, v,
                 sizeof v, NULL) != 0 ||
        strcmp(v, "1") != 0) {
        snprintf(err, errcap, "%s has no schema_migrations table: not a catalog of okphotosd", L->catalog);
        goto rollback;
    }
    if (sqlite3_prepare_v2(db, "SELECT version, name, sha256 FROM schema_migrations ORDER BY version", -1, &st, NULL) != SQLITE_OK)
        goto sqlerr;
    int want = 1, rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        long long ver = sqlite3_column_int64(st, 0);
        const char *name = (const char *)sqlite3_column_text(st, 1);
        const char *sum = (const char *)sqlite3_column_text(st, 2);
        if (ver != want || ver > count) {
            if (ver > count)
                snprintf(err, errcap, "%s: schema version %lld is newer than this program knows (%d); refusing", L->catalog, ver, count);
            else
                snprintf(err, errcap, "%s: schema_migrations has a gap at version %d; refusing", L->catalog, want);
            goto rollback;
        }
        const char *want_name = go_catalog_migration_name(want);
        if (want_name[0] && (!name || strcmp(name, want_name) != 0)) {
            snprintf(err, errcap, "%s: migration %d was recorded with name %s, not this program's %s; refusing", L->catalog, want,
                     name ? name : "NULL", want_name);
            goto rollback;
        }
        if (!sum || strcmp(sum, sha_of(want)) != 0) {
            snprintf(err, errcap, "%s: migration %d was recorded with sha256 %s, not this program's %s; refusing", L->catalog, want,
                     sum ? sum : "NULL", sha_of(want));
            goto rollback;
        }
        want++;
    }
    if (rc != SQLITE_DONE) goto sqlerr;
    sqlite3_finalize(st);
    st = NULL;
    if (want - 1 != count) {
        snprintf(err, errcap, "%s: schema version %d, this program needs %d; refusing", L->catalog, want - 1, count);
        goto rollback;
    }
    if (sql_text(db, "PRAGMA user_version", "", NULL, v, sizeof v, NULL) != 0 || atoi(v) != count) {
        snprintf(err, errcap, "%s: user_version %s does not match schema_migrations (%d); refusing", L->catalog, v, count);
        goto rollback;
    }
    if (sql_text(db, "SELECT value FROM settings WHERE key = 'library_id'", "", NULL, v, sizeof v, &isnull) != 0) goto sqlerr;
    size_t vl = strlen(v);
    int hex = vl == 32;
    for (size_t i = 0; hex && i < vl; i++) hex = (v[i] >= '0' && v[i] <= '9') || (v[i] >= 'a' && v[i] <= 'f');
    if (isnull || !hex) {
        snprintf(err, errcap, "%s records no valid library_id (%s); refusing", L->catalog, isnull ? "none" : v);
        goto rollback;
    }
    memcpy(L->library_id, v, 33);
    if (sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) goto sqlerr;
    /* Per connection (internal/sqlite conn.go); none of these writes the file. */
    if (sqlite3_exec(db, "PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL; PRAGMA temp_store=MEMORY;", NULL, NULL, NULL) != SQLITE_OK)
        goto sqlerr;
    *schema = count;
    return db;
sqlerr:
    snprintf(err, errcap, "%s: %s", L->catalog, sqlite3_errmsg(db));
rollback:
    sqlite3_finalize(st);
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
fail:
    sqlite3_close(db);
    return NULL;
}

/* ---- roots ----------------------------------------------------------------------------------- */

int go_inspect_local(const char *path, const char *library_id, const char *role, char real[PATH_MAX], go_marker *m, char *why,
                     size_t whycap)
{
    char *raw = NULL, e[256];
    struct stat st;
    if (m) memset(m, 0, sizeof *m);
    real[0] = '\0';
    if (!realpath(path, real) || stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(why, whycap, "%s", errno == ENOENT ? "not found" : "not a readable directory");
        real[0] = '\0';
        return GO_INSPECT_NODIR;
    }
    int d = open(real, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int md = d >= 0 ? openat(d, ".okphotos", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
    int f = md >= 0 ? openat(md, "root.json", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) : -1;
    int ferr = errno;
    if (d < 0) {
        snprintf(why, whycap, "not a readable directory");
        return GO_INSPECT_NODIR;
    }
    close(d);
    if (md >= 0) close(md);
    if (f < 0) {
        snprintf(why, whycap, "marker %s", ferr == ENOENT ? "missing" : strerror(ferr));
        return ferr == ENOENT ? GO_INSPECT_MISSING : GO_INSPECT_BAD;
    }
    if (read_fd(f, ".okphotos/root.json", GO_MAX_MARKER, &raw, e, sizeof e) != 0) {
        snprintf(why, whycap, "marker unreadable");
        return GO_INSPECT_BAD;
    }
    sqlite3 *db = NULL;
    char v[64] = "";
    int rc = GO_INSPECT_BAD;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) == SQLITE_OK) {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(db,
                               "SELECT CASE WHEN NOT json_valid(?1) OR json_type(?1) <> 'object' THEN 'marker does not parse'"
                               " WHEN json_extract(?1, '$.format') IS NOT 'okphotos-root' THEN 'marker format'"
                               " WHEN json_type(?1, '$.version') IS NOT 'integer' OR json_extract(?1, '$.version') <> 1"
                               "  THEN 'marker version not supported'"
                               " WHEN json_type(?1, '$.library_id') IS NOT 'text' OR json_type(?1, '$.role') IS NOT 'text'"
                               "  OR json_type(?1, '$.created_at') IS NOT 'text' THEN 'marker does not parse'"
                               " WHEN json_extract(?1, '$.library_id') IS NOT ?2 THEN 'marker of another library'"
                               " WHEN json_extract(?1, '$.role') IS NOT ?3 THEN 'marker for another role'"
                               " ELSE 'ok' END, json_extract(?1, '$.library_id'), json_extract(?1, '$.role'),"
                               " json_extract(?1, '$.created_at')",
                               -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, raw, -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 2, library_id, -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 3, role, -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW) {
                snprintf(v, sizeof v, "%s", (const char *)sqlite3_column_text(q, 0));
                if (m && strcmp(v, "marker does not parse") && strcmp(v, "marker format") && strcmp(v, "marker version not supported")) {
                    const char *x;
                    if ((x = (const char *)sqlite3_column_text(q, 1))) snprintf(m->library_id, sizeof m->library_id, "%s", x);
                    if ((x = (const char *)sqlite3_column_text(q, 2))) snprintf(m->role, sizeof m->role, "%s", x);
                    if ((x = (const char *)sqlite3_column_text(q, 3))) snprintf(m->created_at, sizeof m->created_at, "%s", x);
                    m->valid = 1;
                }
            }
        }
        sqlite3_finalize(q);
    }
    sqlite3_close(db);
    free(raw);
    if (strcmp(v, "ok") == 0) {
        why[0] = '\0';
        return GO_INSPECT_OK;
    }
    snprintf(why, whycap, "%s", v[0] ? v : "marker cannot be checked");
    if (strcmp(v, "marker of another library") == 0 || strcmp(v, "marker for another role") == 0) rc = GO_INSPECT_FOREIGN;
    return rc;
}

static void check_root(go_layout *L, int role)
{
    go_root *r = &L->roots[role];
    char real[PATH_MAX];
    if (go_inspect_local(r->path, L->library_id, go_role_names[role], real, NULL, r->why, sizeof r->why) != GO_INSPECT_OK) return;
    snprintf(r->real, sizeof r->real, "%s", real);
    r->state = GO_ROOT_ONLINE;
    r->why[0] = '\0';
}

void go_check_roots(go_layout *L)
{
    for (int r = GO_WORKING; r <= GO_PICKED; r++)
        if (L->roots[r].state == GO_ROOT_OFFLINE) check_root(L, r);
}
