/* im_go.c - the import module in a Go layout (native/EXISTING.md): okphotosd's source rules
 * (internal/ingest scan.go CheckSource/walk, sources.go, sources_linux.go), settings from
 * config.json, and add in place on a local or an authorized okdisk:// tier root
 * (internal/reconcile inplace.go, catalogue.go; okdisk roots through od_client.h, read only).
 * The import job itself is im_gorun.c.
 *
 * Sources are any readable local directory. The source path and everything below it is opened
 * from "/" one component at a time with O_NOFOLLOW (O_NOATIME where the kernel allows it): a
 * symlink is refused, never followed, and nothing in a source is ever written.
 */
#include "im.h"
#include "od_client.h"
#include "plat.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#ifdef __APPLE__
#include <sys/mount.h>
#endif
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#ifndef O_NOATIME
#define O_NOATIME 0
#endif

/* ---- paths --------------------------------------------------------------------------------------- */

static int code_of(int e) {
    switch (e) {
    case ENOENT: return IM_E_NOTFOUND;
    case ENOTDIR: return IM_E_NOTDIR;
    case ELOOP: case EACCES: case EPERM: case EMLINK: return IM_E_DENIED;
    }
    return IM_E_IO;
}

int im_go_open(const char *abs, int want) {
    if (!abs || !im_clean_abs(abs)) return -IM_E_DENIED;
    int dfd = open("/", APP_O_SEARCH | O_CLOEXEC);
    if (dfd < 0) return -IM_E_IO;
    if (strcmp(abs, "/") == 0) {
        close(dfd);
        if (want != 'd') return -IM_E_NOTDIR;
        int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        return fd < 0 ? -code_of(errno) : fd;
    }
    const char *p = abs + 1;
    for (;;) {
        const char *slash = strchr(p, '/');
        size_t n = slash ? (size_t)(slash - p) : strlen(p);
        char comp[NAME_MAX + 1];
        if (n == 0 || n > NAME_MAX) { close(dfd); return -IM_E_DENIED; }
        memcpy(comp, p, n);
        comp[n] = 0;
        int last = slash == NULL, fd, e;
        if (!last) {
            fd = openat(dfd, comp, APP_O_SEARCH | O_NOFOLLOW | O_CLOEXEC);
        } else {
            int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOATIME | (want == 'd' ? O_DIRECTORY : O_NONBLOCK);
            fd = openat(dfd, comp, flags);
            if (fd < 0 && errno == EPERM && O_NOATIME) fd = openat(dfd, comp, flags & ~O_NOATIME);
        }
        e = errno;
        if (fd < 0) {
            struct stat lst;
            int link = fstatat(dfd, comp, &lst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(lst.st_mode);
            close(dfd);
            return link ? -IM_E_DENIED : -code_of(e);
        }
        close(dfd);
        dfd = fd;
        if (last) break;
        p = slash + 1;
    }
    if (want == 'f') {
        struct stat st;
        if (fstat(dfd, &st) != 0 || !S_ISREG(st.st_mode)) {
            int dir = S_ISDIR(st.st_mode);
            close(dfd);
            return dir ? -IM_E_NOTDIR : -IM_E_DENIED;
        }
        int fl = fcntl(dfd, F_GETFL);
        if (fl >= 0) fcntl(dfd, F_SETFL, fl & ~O_NONBLOCK);
    }
    return dfd;
}

/* scan.go within: both sides resolved where possible. */
int im_go_within(const char *parent, const char *child) {
    if (!parent || !*parent || !child || !*child) return 0;
    char *pp = realpath(parent, NULL), *cc = realpath(child, NULL);
    const char *p = pp ? pp : parent, *c = cc ? cc : child;
    size_t n = strlen(p);
    int in = strcmp(p, c) == 0 || strcmp(p, "/") == 0 || (strncmp(c, p, n) == 0 && c[n] == '/');
    free(pp);
    free(cc);
    return in;
}

/* The configured local path of a root role ("" when unset or okdisk://). */
static int local_root(app *a, const char *role, char *out, size_t cap) {
    app_root r;
    out[0] = 0;
    if (app_root_get(a, role, &r) != 0 || r.state == APP_ROOT_UNSET || r.okdisk || !r.path[0]) return 0;
    snprintf(out, cap, "%s", r.path);
    return 1;
}

/* p relative to the root at rp (resolved), "" at the root itself; malloc'd. */
static char *rel_below(const char *rp, const char *p) {
    char *rr = realpath(rp, NULL), *pr = realpath(p, NULL);
    const char *r = rr ? rr : rp, *q = pr ? pr : p;
    size_t n = strlen(r);
    char *out = NULL;
    if (strcmp(r, q) == 0) out = im_strdup("");
    else if (strcmp(r, "/") == 0) out = im_strdup(q + 1);
    else if (strncmp(q, r, n) == 0 && q[n] == '/') out = im_strdup(q + n + 1);
    free(rr);
    free(pr);
    return out;
}

static const char *const go_roles[4] = {"working", "picked", "backup", "previews"};

const char *im_go_in_root(app *a, const char *p, char **folder) {
    *folder = NULL;
    for (int i = 0; i < 4; i++) {
        char rp[PATH_MAX];
        if (!local_root(a, go_roles[i], rp, sizeof rp) || !im_go_within(rp, p)) continue;
        *folder = rel_below(rp, p);
        if (!*folder) *folder = im_strdup("");
        return go_roles[i];
    }
    return NULL;
}

int im_go_check_source(app *a, const char *source, const char **role, char **folder) {
    *role = NULL;
    *folder = NULL;
    int fd = im_go_open(source, 'd');
    if (fd < 0) return fd;
    close(fd);
    const char *own[3] = {a->state_dir, a->cache_dir, a->temp_dir};
    for (int i = 0; i < 3; i++)
        if (own[i] && im_go_within(own[i], source)) return 409;
    char rp[PATH_MAX];
    for (int i = 2; i < 4; i++)
        if (local_root(a, go_roles[i], rp, sizeof rp) && im_go_within(rp, source)) return 409;
    for (int i = 0; i < 2; i++) {
        if (!local_root(a, go_roles[i], rp, sizeof rp) || !im_go_within(rp, source)) continue;
        *role = go_roles[i];
        *folder = rel_below(rp, source);
        if (!*folder && !(*folder = im_strdup(""))) return -IM_E_IO;
        return 0;
    }
    return 0;
}

int im_go_skip_set(app *a, int in_root, im_devino *out, int cap) {
    int n = 0;
    const char *own[3] = {a->state_dir, a->cache_dir, a->temp_dir};
    struct stat st;
    for (int i = 0; i < 3 && n < cap; i++)
        if (own[i] && stat(own[i], &st) == 0 && S_ISDIR(st.st_mode)) out[n++] = (im_devino){st.st_dev, st.st_ino};
    for (int i = 0; i < 4 && n < cap && !in_root; i++) {
        char rp[PATH_MAX];
        if (local_root(a, go_roles[i], rp, sizeof rp) && stat(rp, &st) == 0 && S_ISDIR(st.st_mode))
            out[n++] = (im_devino){st.st_dev, st.st_ino};
    }
    return n;
}

/* ---- settings (config.json) ---------------------------------------------------------------------- */

int64_t im_go_setting(app *a, const char *path, int64_t dflt) {
    char *json = NULL;
    if (app_settings_json(a, &json) != 0 || !json) return dflt;
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int64_t v = dflt;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT json_type(?1, ?2), json_extract(?1, ?2)", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, path, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) == SQLITE_TEXT &&
            strcmp((const char *)sqlite3_column_text(st, 0), "integer") == 0)
            v = sqlite3_column_int64(st, 1);
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    free(json);
    return v;
}

int64_t im_go_inbox_min_free(app *a) {
    int64_t v = im_go_setting(a, "$.cache.inbox_min_free_bytes", 0);
    return v > 0 ? v : IM_GO_INBOX_MIN_FREE_DEFAULT; /* ingest.New: <= 0 is the default */
}

/* ---- GET /api/import/sources ---------------------------------------------------------------------- */

typedef struct volume {
    char *path, *fstype;
    int ro;
} volume;

/* sources_linux.go unescapeMount: \ooo octal escapes. */
static void unescape_mount(char *s) {
    char *o = s;
    for (char *p = s; *p; p++) {
        if (p[0] == '\\' && p[1] >= '0' && p[1] <= '3' && p[2] >= '0' && p[2] <= '7' && p[3] >= '0' && p[3] <= '7') {
            *o++ = (char)((p[1] - '0') * 64 + (p[2] - '0') * 8 + (p[3] - '0'));
            p += 3;
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
}

static int by_vol(const void *x, const void *y) { return strcmp(((const volume *)x)->path, ((const volume *)y)->path); }

/* mountedVolumes: mounts below /run/media/, /media/ and /mnt/ of /proc/self/mountinfo on Linux,
 * and /Volumes on macOS (internal/ingest/sources_darwin.go). */
static size_t mounted_volumes(volume **out) {
    const char *file = NULL;
#ifndef __APPLE__
    file = "/proc/self/mountinfo";
#endif
#ifdef APP_TEST_HOOKS
    /* Tests only: a mountinfo file instead of the machine's (the real mounts are never touched). */
    const char *t = getenv("OKPHOTOS_TEST_MOUNTINFO");
    if (t && *t) file = t;
#endif
    *out = NULL;
#ifdef __APPLE__
    if (!file) {
        DIR *d = opendir("/Volumes");
        if (!d) return 0;
        volume *v = NULL;
        size_t n = 0, cap = 0;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!de->d_name[0] || de->d_name[0] == '.') continue;
            char p[PATH_MAX];
            if (snprintf(p, sizeof p, "/Volumes/%s", de->d_name) >= (int)sizeof p) continue;
            struct stat lst;
            if (lstat(p, &lst) != 0) continue;
            if (S_ISLNK(lst.st_mode)) {
                char real[PATH_MAX];
                if (!realpath(p, real) || strcmp(real, "/") == 0) continue;
            }
            struct statfs sf;
            if (statfs(p, &sf) != 0 || (sf.f_flags & MNT_ROOTFS)) continue;
            if (n == cap) {
                cap = cap ? cap * 2 : 8;
                volume *nv = realloc(v, cap * sizeof *nv);
                if (!nv) break;
                v = nv;
            }
            v[n].path = im_strdup(p);
            v[n].fstype = im_strdup(sf.f_fstypename);
            v[n].ro = (sf.f_flags & MNT_RDONLY) != 0;
            if (!v[n].path || !v[n].fstype) { free(v[n].path); free(v[n].fstype); break; }
            n++;
        }
        closedir(d);
        if (n) qsort(v, n, sizeof *v, by_vol);
        *out = v;
        return n;
    }
#endif
    FILE *f = fopen(file, "re");
    if (!f) return 0;
    static const char *const parents[] = {"/run/media/", "/media/", "/mnt/"};
    volume *v = NULL;
    size_t n = 0, cap = 0;
    char *line = NULL;
    size_t lcap = 0;
    while (getline(&line, &lcap, f) > 0) {
        char *fields[64];
        int nf = 0;
        for (char *s = strtok(line, " \t\n"); s && nf < 64; s = strtok(NULL, " \t\n")) fields[nf++] = s;
        if (nf < 10) continue;
        int sep = -1;
        for (int i = 6; i < nf; i++)
            if (strcmp(fields[i], "-") == 0) { sep = i; break; }
        if (sep < 0 || sep + 1 >= nf) continue;
        unescape_mount(fields[4]);
        const char *mp = fields[4];
        int ok = 0;
        for (int i = 0; i < 3; i++)
            if (strncmp(mp, parents[i], strlen(parents[i])) == 0 && strlen(mp) > strlen(parents[i])) ok = 1;
        for (size_t i = 0; ok && i < n; i++)
            if (strcmp(v[i].path, mp) == 0) ok = 0;
        if (!ok) continue;
        int ro = 0;
        for (char *o = fields[5], *next; o; o = next) {
            next = strchr(o, ',');
            if (next) *next++ = 0;
            if (strcmp(o, "ro") == 0) ro = 1;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 8;
            volume *nv = realloc(v, cap * sizeof *nv);
            if (!nv) break;
            v = nv;
        }
        v[n].path = im_strdup(mp);
        v[n].fstype = im_strdup(fields[sep + 1]);
        v[n].ro = ro;
        if (!v[n].path || !v[n].fstype) { free(v[n].path); free(v[n].fstype); break; }
        n++;
    }
    free(line);
    fclose(f);
    if (n) qsort(v, n, sizeof *v, by_vol);
    *out = v;
    return n;
}

static int in_roots(app *a, const char *p) {
    char rp[PATH_MAX];
    for (int i = 0; i < 4; i++)
        if (local_root(a, go_roles[i], rp, sizeof rp) && im_go_within(rp, p)) return 1;
    return 0;
}

/* sources.go humanGB. */
static void human_gb(int64_t n, char *out, size_t cap) {
    double gb = (double)n / 1e9;
    if (gb >= 1000) snprintf(out, cap, "%.1f TB", gb / 1000);
    else if (gb >= 10) snprintf(out, cap, "%.0f GB", gb);
    else snprintf(out, cap, "%.1f GB", gb);
}

static void source_obj(im_jb *b, int *first, const char *kind, const char *label, const char *path, const char *fstype,
                       int ro, int have_space, int64_t total, int64_t freeb) {
    im_jb_raw(b, *first ? "{\"kind\":" : ",{\"kind\":");
    *first = 0;
    im_jb_str(b, kind);
    im_jb_raw(b, ",\"label\":");
    im_jb_str(b, label);
    im_jb_raw(b, ",\"path\":");
    im_jb_str(b, path);
    im_jb_raw(b, ",\"fs_type\":");
    im_jb_str(b, fstype); /* NULL -> null */
    im_jb_fmt(b, ",\"read_only\":%s,\"total_bytes\":", ro ? "true" : "false");
    if (have_space) im_jb_fmt(b, "%lld,\"free_bytes\":%lld}", (long long)total, (long long)freeb);
    else im_jb_raw(b, "null,\"free_bytes\":null}");
}

static const char *base_of(const char *p) {
    const char *s = strrchr(p, '/');
    return s && s[1] ? s + 1 : p;
}

int im_go_sources_json(app *a, im_jb *b) {
    int first = 1;
    volume *v = NULL;
    size_t n = mounted_volumes(&v);
    for (size_t i = 0; i < n; i++) {
        if (!in_roots(a, v[i].path)) {
            const char *kind = "drive";
            char dcim[PATH_MAX];
            struct stat st;
            snprintf(dcim, sizeof dcim, "%s/DCIM", v[i].path);
            if (stat(dcim, &st) == 0 && S_ISDIR(st.st_mode)) kind = "card";
            char label[PATH_MAX + 32];
            snprintf(label, sizeof label, "%s", base_of(v[i].path));
            struct statvfs sv;
            int sp = statvfs(v[i].path, &sv) == 0;
            int64_t unit = (int64_t)(sv.f_frsize ? sv.f_frsize : sv.f_bsize);
            int64_t total = sp ? (int64_t)sv.f_blocks * unit : 0, freeb = sp ? (int64_t)sv.f_bavail * unit : 0;
            if (sp) {
                char h[32];
                human_gb(total, h, sizeof h);
                snprintf(label, sizeof label, "%s (%s)", base_of(v[i].path), h);
            }
            source_obj(b, &first, kind, label, v[i].path, v[i].fstype, v[i].ro, sp, total, freeb);
        }
        free(v[i].path);
        free(v[i].fstype);
    }
    free(v);
    const char *home = getenv("HOME");
    if (home && *home && !in_roots(a, home)) source_obj(b, &first, "home", "Home", home, NULL, 0, 0, 0, 0);
    /* recent: RecentSources(5), each still a directory and not in a root */
    char *recent[5];
    int nr = 0;
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(a->db, "SELECT source FROM imports GROUP BY source ORDER BY max(seq) DESC LIMIT 5", -1, &st, NULL);
    while (rc == SQLITE_OK && nr < 5 && sqlite3_step(st) == SQLITE_ROW) {
        const char *s = (const char *)sqlite3_column_text(st, 0);
        if (s && (recent[nr] = im_strdup(s))) nr++;
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&a->mu);
    if (rc != SQLITE_OK) return -1;
    for (int i = 0; i < nr; i++) {
        struct stat sb;
        if (stat(recent[i], &sb) == 0 && S_ISDIR(sb.st_mode) && !in_roots(a, recent[i]))
            source_obj(b, &first, "recent", base_of(recent[i]), recent[i], NULL, 0, 0, 0, 0);
        free(recent[i]);
    }
    return 0;
}

/* ---- add in place (internal/reconcile inplace.go, catalogue.go) ----------------------------------- */

typedef struct ipf {
    int role; /* 0 working, 1 picked */
    char *rel;
} ipf;

typedef struct ipw {
    ipf *v;
    size_t n, cap;
    ok_job *job;
} ipw;

/* fsx Dir.Walk: every regular file below rel, `.okphotos/` at the top of the root skipped;
 * symlinks and special files are not files. */
static int ip_walk(ipw *w, int role, int dfd, const char *rel) {
    DIR *dir = fdopendir(dfd);
    if (!dir) { close(dfd); return -1; }
    struct dirent *e;
    int rc = 0;
    while (rc == 0 && (e = readdir(dir))) {
        if (ok_job_cancelled(w->job)) { rc = -2; break; }
        const char *name = e->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        if (!*rel && strcmp(name, ".okphotos") == 0) continue;
        struct stat st;
        if (fstatat(dirfd(dir), name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        char *r = *rel ? im_printf("%s/%s", rel, name) : im_strdup(name);
        if (!r) { rc = -1; break; }
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(dirfd(dir), name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0) rc = ip_walk(w, role, sub, r);
            free(r);
            continue;
        }
        if (!S_ISREG(st.st_mode)) { free(r); continue; }
        if (w->n == w->cap) {
            size_t cap = w->cap ? w->cap * 2 : 64;
            ipf *nv = realloc(w->v, cap * sizeof *nv);
            if (!nv) { free(r); rc = -1; break; }
            w->v = nv;
            w->cap = cap;
        }
        w->v[w->n].role = role;
        w->v[w->n++].rel = r;
    }
    closedir(dir);
    return rc;
}

/* reconcile ignoredRel: a segment starting with '.'; isSidecar: *.okp. */
static int ignored_rel(const char *rel) {
    for (const char *s = rel; s; s = strchr(s, '/') ? strchr(s, '/') + 1 : NULL)
        if (*s == '.') return 1;
    return 0;
}

static int is_sidecar(const char *rel) {
    size_t n = strlen(rel);
    return n >= 4 && strcasecmp(rel + n - 4, ".okp") == 0;
}

static int by_ipf(const void *x, const void *y) {
    const ipf *a = x, *b = y;
    /* inplace.go sorts by role name descending ("working" > "picked"): the working root first,
     * whatever its comment says; so a name or bytes found in both roots go to the working one. */
    if (a->role != b->role) return a->role < b->role ? -1 : 1;
    return strcmp(a->rel, b->rel);
}

/* A usable sidecar (storage.ParseSidecar + readSidecar's checks), or a problem. */
typedef struct sidecar {
    int present, usable;
    const char *problem; /* "", "unreadable", "invalid", "newer_version", "other_file" */
    int rating;
    char flag[8], label[8];
    int64_t meta_rev, edit_rev;
    char *edit;          /* compact JSON object, or NULL */
    char **keywords;
    size_t n_keywords;
    char captured_at[24], captured_offset[8];
    int has_captured;
    char imported_at[24]; /* catalog.FormatTime of its imported_at, "" when not RFC 3339 */
} sidecar;

static void sidecar_free(sidecar *s) {
    free(s->edit);
    im_strings_free(s->keywords, s->n_keywords);
    memset(s, 0, sizeof *s);
}

static int one_of(const char *v, const char *const *list) {
    for (int i = 0; list[i]; i++)
        if (strcmp(v, list[i]) == 0) return 1;
    return 0;
}

static int two(const char *p) { return isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) ? (p[0] - '0') * 10 + (p[1] - '0') : -1; }

/* time.Parse(time.RFC3339, s) -> catalog.FormatTime (UTC, whole seconds); 0 or -1. */
static int rfc3339_utc(const char *s, char out[24]) {
    size_t n = strlen(s);
    if (n < 20 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != 't') || s[13] != ':' || s[16] != ':') return -1;
    struct tm tm = {0};
    for (int i = 0; i < 4; i++)
        if (!isdigit((unsigned char)s[i])) return -1;
    tm.tm_year = atoi(s) - 1900;
    tm.tm_mon = two(s + 5) - 1;
    tm.tm_mday = two(s + 8);
    tm.tm_hour = two(s + 11);
    tm.tm_min = two(s + 14);
    tm.tm_sec = two(s + 17);
    if (tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_hour < 0 || tm.tm_hour > 23 ||
        tm.tm_min < 0 || tm.tm_min > 59 || tm.tm_sec < 0 || tm.tm_sec > 59)
        return -1;
    const char *p = s + 19;
    if (*p == '.') {
        p++;
        if (!isdigit((unsigned char)*p)) return -1;
        while (isdigit((unsigned char)*p)) p++;
    }
    long off = 0;
    if (*p == 'Z' || *p == 'z') {
        p++;
    } else if ((*p == '+' || *p == '-') && two(p + 1) >= 0 && p[3] == ':' && two(p + 4) >= 0) {
        off = (two(p + 1) * 60L + two(p + 4)) * 60L * (*p == '-' ? -1 : 1);
        p += 6;
    } else {
        return -1;
    }
    if (*p) return -1;
    time_t t = timegm(&tm) - off;
    struct tm u;
    gmtime_r(&t, &u);
    strftime(out, 24, "%Y-%m-%dT%H:%M:%SZ", &u);
    return 0;
}

static int valid_captured(const char *s) { /* catalog.ValidCapturedAt (non-empty) */
    if (strlen(s) != 19) return 0;
    for (int i = 0; i < 19; i++) {
        char c = s[i];
        int sepok = (i == 4 || i == 7) ? c == '-' : i == 10 ? c == 'T' : (i == 13 || i == 16) ? c == ':' : isdigit((unsigned char)c);
        if (!sepok) return 0;
    }
    char tmp[24], out[24];
    snprintf(tmp, sizeof tmp, "%sZ", s);
    return rfc3339_utc(tmp, out) == 0;
}

/* readSidecar + storage.ParseSidecar on the bytes of rel.okp beside an original hashing to sha.
 * A sidecar that does not parse, has a newer version or belongs to other bytes is reported
 * (problem) and not used; it is never rewritten or removed here. */
static void parse_sidecar(const char *text, size_t len, const uint8_t sha[32], sidecar *sc) {
    static const char *const flags[] = {"pick", "none", "reject", NULL};
    static const char *const labels[] = {"none", "red", "yellow", "green", "blue", "purple", NULL};
    memset(sc, 0, sizeof *sc);
    sc->present = 1;
    sc->problem = "invalid";
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK) goto out;
    /* json.Unmarshal into storage.Sidecar: a field of another JSON type is an error, a missing
     * one its zero value, unknown fields are ignored. */
#define TY(path, types) " ifnull(json_type(?1, '" path "'), 'null') IN (" types ", 'null'),"
    if (sqlite3_prepare_v2(db,
            "SELECT json_valid(?1) AND json_type(?1) = 'object'," /* 0 */
            TY("$.format", "'text'") " ifnull(json_extract(?1, '$.format'), '')," /* 1, 2 */
            TY("$.version", "'integer'") " ifnull(json_extract(?1, '$.version'), 0)," /* 3, 4 */
            TY("$.sha256", "'text'") " ifnull(json_extract(?1, '$.sha256'), '')," /* 5, 6 */
            TY("$.meta_rev", "'integer'") " ifnull(json_extract(?1, '$.meta_rev'), 0)," /* 7, 8 */
            TY("$.marks", "'object'") /* 9 */
            TY("$.marks.rating", "'integer'") " ifnull(json_extract(?1, '$.marks.rating'), 0)," /* 10, 11 */
            TY("$.marks.flag", "'text'") " ifnull(json_extract(?1, '$.marks.flag'), '')," /* 12, 13 */
            TY("$.marks.label", "'text'") " ifnull(json_extract(?1, '$.marks.label'), '')," /* 14, 15 */
            TY("$.keywords", "'array'") /* 16 */
            " (SELECT count(*) FROM json_each(?1, '$.keywords') WHERE type <> 'text')," /* 17 */
            TY("$.edit_rev", "'integer'") " ifnull(json_extract(?1, '$.edit_rev'), 0)," /* 18, 19 */
            " CASE WHEN json_type(?1, '$.edit') = 'object' THEN json(json_extract(?1, '$.edit')) END," /* 20 */
            TY("$.captured_at", "'text'") " json_extract(?1, '$.captured_at')," /* 21, 22 */
            TY("$.captured_offset", "'text'") " json_extract(?1, '$.captured_offset')," /* 23, 24 */
            TY("$.imported_at", "'text'") " ifnull(json_extract(?1, '$.imported_at'), '')," /* 25, 26 */
            TY("$.size", "'integer'") TY("$.name", "'text'") TY("$.written_at", "'text'") /* 27, 28, 29 */
            " 1",
            -1, &st, NULL) != SQLITE_OK)
        goto out;
#undef TY
    sqlite3_bind_text(st, 1, text, (int)len, SQLITE_STATIC);
    if (sqlite3_step(st) != SQLITE_ROW || !sqlite3_column_int(st, 0)) goto out;
    static const int must[] = {1, 3, 5, 7, 9, 10, 12, 14, 16, 18, 21, 23, 25, 27, 28, 29};
    for (size_t i = 0; i < sizeof must / sizeof must[0]; i++)
        if (!sqlite3_column_int(st, must[i])) goto out;
    if (sqlite3_column_int(st, 17) != 0) goto out;
    if (strcmp((const char *)sqlite3_column_text(st, 2), "okphotos-sidecar") != 0) goto out;
    int64_t version = sqlite3_column_int64(st, 4);
    if (version > 1) { sc->problem = "newer_version"; goto out; }
    if (version < 1) goto out;
    const char *hex = (const char *)sqlite3_column_text(st, 6);
    if (strlen(hex) != 64) goto out;
    for (int i = 0; i < 64; i++)
        if (!isxdigit((unsigned char)hex[i])) goto out;
    char want[65];
    im_hex(sha, 32, want);
    if (strcasecmp(hex, want) != 0) { sc->problem = "other_file"; goto out; }
    int64_t rating = sqlite3_column_int64(st, 11);
    const char *flag = (const char *)sqlite3_column_text(st, 13), *label = (const char *)sqlite3_column_text(st, 15);
    if (rating < 0 || rating > 5 || !one_of(flag, flags) || !one_of(label, labels)) goto out; /* validMarks */
    sc->rating = (int)rating;
    snprintf(sc->flag, sizeof sc->flag, "%s", flag);
    snprintf(sc->label, sizeof sc->label, "%s", label);
    sc->meta_rev = sqlite3_column_int64(st, 8);
    sc->edit_rev = sqlite3_column_int64(st, 19);
    if (sqlite3_column_type(st, 20) == SQLITE_TEXT) sc->edit = im_strdup((const char *)sqlite3_column_text(st, 20));
    if (sqlite3_column_type(st, 22) == SQLITE_TEXT) {
        const char *c = (const char *)sqlite3_column_text(st, 22);
        if (valid_captured(c)) {
            sc->has_captured = 1;
            snprintf(sc->captured_at, sizeof sc->captured_at, "%s", c);
            if (sqlite3_column_type(st, 24) == SQLITE_TEXT)
                snprintf(sc->captured_offset, sizeof sc->captured_offset, "%s", (const char *)sqlite3_column_text(st, 24));
        }
    }
    if (rfc3339_utc((const char *)sqlite3_column_text(st, 26), sc->imported_at) != 0) sc->imported_at[0] = 0;
    sqlite3_finalize(st);
    st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT value FROM json_each(?1, '$.keywords')", -1, &st, NULL) != SQLITE_OK) goto out;
    sqlite3_bind_text(st, 1, text, (int)len, SQLITE_STATIC);
    size_t cap = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (sc->n_keywords == cap) {
            cap = cap ? cap * 2 : 8;
            char **nk = realloc(sc->keywords, cap * sizeof *nk);
            if (!nk) goto out;
            sc->keywords = nk;
        }
        char *k = im_strdup((const char *)sqlite3_column_text(st, 0));
        if (!k) goto out;
        sc->keywords[sc->n_keywords++] = k;
    }
    sc->usable = 1;
    sc->problem = "";
out:
    sqlite3_finalize(st);
    sqlite3_close(db);
    if (!sc->usable) {
        const char *p = sc->problem;
        sidecar_free(sc);
        sc->present = 1;
        sc->problem = p;
    }
}

/* rel.okp beside the original (at most 4 MiB). */
static void read_sidecar(const char *root, const char *rel, const uint8_t sha[32], sidecar *sc) {
    memset(sc, 0, sizeof *sc);
    sc->problem = "";
    char *srel = im_printf("%s.okp", rel);
    int fd = srel ? app_open_beneath(root, srel, 'f') : -ENOMEM;
    free(srel);
    if (fd == -ENOENT) return;
    struct stat st;
    char *buf = NULL;
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size > (4 << 20) || !(buf = malloc((size_t)st.st_size + 1)) ||
        pread(fd, buf, (size_t)st.st_size, 0) != st.st_size) {
        if (fd >= 0) close(fd);
        free(buf);
        sc->present = 1;
        sc->problem = "unreadable";
        return;
    }
    close(fd);
    parse_sidecar(buf, (size_t)st.st_size, sha, sc);
    free(buf);
}

static int go_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

/* setKeywords: keywords by name (created when missing), meta_rev untouched. */
static int set_keywords(sqlite3 *db, int64_t id, const sidecar *sc, const char *now) {
    int rc = SQLITE_OK;
    for (size_t i = 0; rc == SQLITE_OK && i < sc->n_keywords; i++) {
        const char *k = sc->keywords[i];
        while (go_space(*k)) k++;
        char *t = im_strdup(k);
        if (!t) return SQLITE_NOMEM;
        size_t n = strlen(t);
        while (n && go_space(t[n - 1])) t[--n] = 0;
        char *fold = n ? im_fold(t) : NULL;
        if (n && !fold) rc = SQLITE_NOMEM;
        if (rc == SQLITE_OK && n)
            rc = im_q_run(db, "INSERT INTO keywords(name, name_fold, created_at) VALUES(?1,?2,?3) ON CONFLICT(name_fold) DO NOTHING",
                          "ttt", t, fold, now);
        if (rc == SQLITE_OK && n)
            rc = im_q_run(db, "INSERT INTO asset_keywords(keyword_id, asset_id) SELECT id, ?1 FROM keywords WHERE name_fold = ?2"
                              " ON CONFLICT DO NOTHING", "it", id, fold);
        free(t);
        free(fold);
    }
    return rc;
}

static char *base_fold(const char *name) {
    size_t e = im_ext_pos(name);
    char *b = strndup(name, e ? e : strlen(name));
    char *f = b ? im_fold(b) : NULL;
    free(b);
    return f;
}

/* stackPartner: a new RAW or JPEG and its unstacked partner of the same base name in its folder
 * become one stack, RAW on top. */
static int stack_partner(sqlite3 *db, int64_t id) {
    sqlite3_stmt *st = NULL;
    int64_t folder = 0;
    char *name = NULL, *kind = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT folder_id, name, kind FROM assets WHERE id = ?1 AND stack_id IS NULL", -1, &st, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            folder = sqlite3_column_int64(st, 0);
            name = im_col_dup(st, 1);
            kind = im_col_dup(st, 2);
        }
    }
    sqlite3_finalize(st);
    st = NULL;
    const char *want = kind && !strcmp(kind, "raw") ? "jpeg" : kind && !strcmp(kind, "jpeg") ? "raw" : NULL;
    int64_t partner = 0;
    if (rc == SQLITE_OK && name && want) {
        char *bf = base_fold(name);
        rc = bf ? sqlite3_prepare_v2(db, "SELECT id, name FROM assets WHERE folder_id = ?1 AND kind = ?2 AND stack_id IS NULL"
                                         " AND trashed_at IS NULL AND copy_of IS NULL AND id <> ?3 ORDER BY id", -1, &st, NULL)
                : SQLITE_NOMEM;
        if (rc == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, folder);
            sqlite3_bind_text(st, 2, want, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 3, id);
            while (!partner && sqlite3_step(st) == SQLITE_ROW) {
                char *f = base_fold((const char *)sqlite3_column_text(st, 1));
                if (f && strcmp(f, bf) == 0) partner = sqlite3_column_int64(st, 0);
                free(f);
            }
        }
        sqlite3_finalize(st);
        free(bf);
    }
    if (rc == SQLITE_OK && partner) {
        int64_t top = strcmp(kind, "raw") == 0 ? id : partner, other = top == id ? partner : id;
        rc = im_q_run(db, "UPDATE assets SET stack_id = ?1, stack_top = (id = ?1) WHERE id IN (?1, ?2)", "ii", top, other);
    }
    free(name);
    free(kind);
    return rc;
}

enum { IP_ADDED, IP_KNOWN, IP_FAILED };

typedef struct ipres {
    long added, known, n_dmg, n_fail;
    im_jb dmg, fl;
} ipres;

static void ip_failed(ipres *res, const char *rel, const char *role, const char *code, const char *msg) {
    im_jb *fl = &res->fl;
    im_jb_raw(fl, fl->n ? ",{\"rel\":" : "{\"rel\":");
    im_jb_str(fl, rel);
    im_jb_raw(fl, ",\"root\":");
    im_jb_str(fl, role);
    im_jb_raw(fl, ",\"error\":");
    im_jb_str(fl, code);
    im_jb_raw(fl, ",\"message\":");
    im_jb_str(fl, msg);
    im_jb_raw(fl, "}");
    res->n_fail++;
    im_log("add in place: %s:%s: %s", role, rel, msg);
}

static void ip_damaged(ipres *res, const char *rel, const char *role, const char *what, int64_t id) {
    im_jb *d = &res->dmg;
    im_jb_raw(d, d->n ? ",{\"rel\":" : "{\"rel\":");
    im_jb_str(d, rel);
    im_jb_fmt(d, ",\"root\":\"%s\",\"damaged\":\"%s\",\"asset_id\":", role, what);
    if (id) im_jb_fmt(d, "%lld}", (long long)id);
    else im_jb_raw(d, "null}");
    res->n_dmg++;
}

/* The SSD copy of an added original (cataloguer.fetch: cache.Adopt into CACHE/originals when
 * the originals cap has room; local_state cached). The native daemon never evicts to make
 * room: without room the file is simply not cached (local_state none), as okphotosd does when
 * eviction cannot free enough. */
typedef struct ipcache {
    int64_t cap, used;
    int counted;
} ipcache;

static int64_t tree_bytes(int dfd) {
    int d = dup(dfd);
    DIR *dir = d >= 0 ? fdopendir(d) : NULL;
    if (!dir) { if (d >= 0) close(d); return 0; }
    int64_t n = 0;
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        struct stat st;
        if (fstatat(dirfd(dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (S_ISREG(st.st_mode)) n += st.st_size;
        else if (S_ISDIR(st.st_mode)) {
            int sub = openat(dirfd(dir), e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0) { n += tree_bytes(sub); close(sub); }
        }
    }
    closedir(dir);
    return n;
}

/* 1 when the copy tmp (in CACHE/tmp, tfd) became CACHE/originals/ab/cd/<sha>.<ext> or that
 * entry exists already; the temp file is gone either way. */
static int ip_cache_original(app *a, ipcache *oc, int tfd, const char *tmp, const uint8_t sha[32], const char *name,
                             int64_t size) {
    char hex[65], ext[20], oname[96];
    im_hex(sha, 32, hex);
    const char *dot = strrchr(name, '.');
    size_t n = dot ? strlen(dot + 1) : 0;
    snprintf(ext, sizeof ext, "bin");
    if (dot && n && n <= 16) { /* storage.OriginalExt */
        int okx = 1;
        for (size_t i = 0; i < n; i++) {
            char c = (char)tolower((unsigned char)dot[1 + i]);
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) okx = 0;
            ext[i] = c;
        }
        ext[okx ? n : 0] = 0;
        if (!okx) snprintf(ext, sizeof ext, "bin");
    }
    snprintf(oname, sizeof oname, "%s.%s", hex, ext);
    int cached = 0;
    if (im_cache_has(a, "originals", oname)) {
        cached = 1;
    } else {
        if (!oc->counted && oc->cap > 0) {
            int od = app_open_in(a, APP_DIR_CACHE, "originals", 'd');
            oc->used = od >= 0 ? tree_bytes(od) : 0;
            if (od >= 0) close(od);
            oc->counted = 1;
        }
        char rel[16];
        snprintf(rel, sizeof rel, "%.2s/%.2s", hex, hex + 2);
        int dfd = oc->used + size <= oc->cap ? im_mkdirs_in_mode(a->cache_dir, "originals", rel, 0700) : -1;
        if (dfd >= 0 && renameat(tfd, tmp, dfd, oname) == 0) {
            im_fsync_dir(dfd);
            oc->used += size;
            cached = 1;
        }
        if (dfd >= 0) close(dfd);
    }
    unlinkat(tfd, tmp, 0);
    return cached;
}

/* The catalog half of adoptFile (insert): the sidecar's marks (metaFor), one transaction that
 * records the file where it is, or finds it known (its place, or the same bytes as an asset:
 * never catalogued twice), or a name conflict. Shared by local and okdisk:// roots. */
static void ip_record(app *a, const char *role, const char *rel, const char *dir, const char *name, const uint8_t sha[32],
                      int64_t size, int fmt, im_meta *m, int has_emb, const sidecar *sc, int cached, ipres *res) {
    char msg[PATH_MAX + 160];
    int64_t known = 0;
    int found = 0, rc;
    /* metaFor: the sidecar's marks and edit as stored (R5); without one a file of the picked
     * root is flagged pick (R4) with meta_rev 1, so the plan writes its sidecar. */
    im_go_asset n = {.sha = sha, .size = size, .fmt = fmt, .damaged = m->ok && m->truncated, .m = m, .has_embedded = has_emb,
                     .source_path = "", .tier = role, .stored_path = rel, .local_state = cached ? "cached" : "none"};
    memcpy(n.rend, sha, 32);
    if (sc->usable) {
        n.rating = sc->rating;
        n.flag = sc->flag;
        n.label = sc->label;
        n.meta_rev = sc->meta_rev < 1 ? 1 : sc->meta_rev;
        n.sidecar_rev_stored = n.meta_rev;
        n.edit_json = sc->edit && sc->edit[0] == '{' ? sc->edit : NULL;
        n.edit_rev = n.edit_json ? (sc->edit_rev < 1 ? 1 : sc->edit_rev) : 0;
        if (sc->has_captured) {
            n.captured_at = sc->captured_at;
            n.captured_offset = sc->captured_offset;
        }
        if (sc->imported_at[0]) n.imported_at = sc->imported_at;
    } else if (strcmp(role, "picked") == 0) {
        n.flag = "pick";
        n.meta_rev = 1;
    }
    char *now = im_now_text();
    char *fpath = NULL, *wp = NULL;
    int64_t dup = 0, folder_id = 0, id = 0, before_f = 0, after_f = 0, taken = 0;
    int trash_only = 0, out = IP_FAILED, conflict = 0;
    pthread_mutex_lock(&a->tier_mu);
    pthread_mutex_lock(&a->mu);
    sqlite3 *db = a->db;
    rc = now ? im_q_exec(db, "BEGIN IMMEDIATE") : SQLITE_NOMEM;
    if (rc == SQLITE_OK) rc = im_q_int(db, &known, &found, "SELECT id FROM assets WHERE tier = ?1 AND stored_path = ?2", "tt", role, rel);
    if (rc == SQLITE_OK && found) out = IP_KNOWN;
    if (rc == SQLITE_OK && !found) rc = im_match_sha(db, sha, &dup, &trash_only);
    if (rc == SQLITE_OK && !found && dup) out = IP_KNOWN; /* the bytes of an asset: not catalogued twice */
    if (rc == SQLITE_OK && !found && !dup) {
        if (!im_valid_name(name) || !im_valid_folder(dir, 0)) {
            conflict = 2;
        } else {
            if (trash_only && im_derived_sha(sha, n.rend) != 0) rc = SQLITE_ERROR;
            if (rc == SQLITE_OK) rc = im_q_int(db, &before_f, NULL, "SELECT count(*) FROM folders", "");
            if (rc == SQLITE_OK) rc = im_ensure_folder(db, dir, &folder_id, &fpath);
            if (rc == SQLITE_OK) rc = im_q_int(db, &after_f, NULL, "SELECT count(*) FROM folders", "");
            char *fold = rc == SQLITE_OK ? im_fold(name) : NULL;
            if (rc == SQLITE_OK && !fold) rc = SQLITE_NOMEM;
            int tf = 0;
            if (rc == SQLITE_OK)
                rc = im_q_int(db, &taken, &tf, "SELECT id FROM assets WHERE folder_id = ?1 AND name_fold = ?2", "it", folder_id, fold);
            free(fold);
            if (rc == SQLITE_OK && tf) {
                conflict = 1;
            } else if (rc == SQLITE_OK) {
                wp = im_printf("%s/%s", fpath, name);
                n.folder_id = folder_id;
                n.name = name;
                n.want_path = wp;
                rc = wp ? im_go_insert_asset(db, &n, &id) : SQLITE_NOMEM;
                if (rc == SQLITE_OK) rc = set_keywords(db, id, sc, now);
                if (rc == SQLITE_OK && n.edit_json)
                    rc = im_q_run(db, "INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?1,?2,?3,'From sidecar',?4)",
                                  "iitt", id, n.edit_rev, now, n.edit_json);
                if (rc == SQLITE_OK) rc = stack_partner(db, id);
                if (rc == SQLITE_OK) out = IP_ADDED;
            }
        }
    }
    if (rc == SQLITE_OK && (out == IP_ADDED || conflict == 1)) rc = im_q_exec(db, "COMMIT"); /* Go keeps the folder of a conflict */
    else if (rc == SQLITE_OK) im_q_exec(db, "ROLLBACK");
    if (rc != SQLITE_OK) im_rollback(db);
    pthread_mutex_unlock(&a->mu);
    pthread_mutex_unlock(&a->tier_mu);
    if (rc != SQLITE_OK) {
        snprintf(msg, sizeof msg, "%s:%s: the catalog refused the file", role, rel);
        ip_failed(res, rel, role, "internal_error", msg);
    } else if (conflict == 1) {
        snprintf(msg, sizeof msg, "the folder \"%s\" already has another photo named \"%s\"", dir, name);
        ip_failed(res, rel, role, "dest_exists", msg);
    } else if (conflict == 2) {
        snprintf(msg, sizeof msg, "%s:%s is not a valid library name", role, rel);
        ip_failed(res, rel, role, "bad_request", msg);
    } else if (out == IP_KNOWN) {
        res->known++;
    } else if (out == IP_ADDED) {
        res->added++;
        if (n.damaged) ip_damaged(res, rel, role, "truncated", id);
        if (memcmp(n.rend, sha, 32) != 0) im_go_seed(a, sha, n.rend);
        char ev[128];
        snprintf(ev, sizeof ev, "{\"reason\":\"import\",\"ids\":[%lld],\"folder_ids\":[%lld]}", (long long)id, (long long)folder_id);
        app_jobs_publish(a->jobs, "assets", ev);
        if (after_f != before_f) app_jobs_publish(a->jobs, "folders", "{\"reason\":\"import\"}");
    }
    free(now);
    free(fpath);
    free(wp);
}


/* adoptFile for a file whose place nothing accounts for: read once (hash, and the SSD copy),
 * its sidecar, the first decode, then one transaction records it where it is. */
static void ip_adopt(app *a, ipcache *oc, ok_job *job, const char *root, const char *role, const char *rel, ipres *res) {
    const char *slash = strrchr(rel, '/');
    char msg[PATH_MAX + 160];
    if (!slash) {
        snprintf(msg, sizeof msg, "%s:%s is at the top of the root; photos live in folders", role, rel);
        ip_failed(res, rel, role, "bad_request", msg);
        return;
    }
    char *dir = strndup(rel, (size_t)(slash - rel));
    const char *name = slash + 1;
    int64_t known = 0;
    int found = 0;
    pthread_mutex_lock(&a->mu);
    int rc = im_q_int(a->db, &known, &found, "SELECT id FROM assets WHERE tier = ?1 AND stored_path = ?2", "tt", role, rel);
    pthread_mutex_unlock(&a->mu);
    if (rc != SQLITE_OK || !dir) {
        ip_failed(res, rel, role, "internal_error", "the catalog cannot be read");
        free(dir);
        return;
    }
    if (found) { res->known++; free(dir); return; }
    int fd = app_open_beneath(root, rel, 'f');
    if (fd < 0) {
        snprintf(msg, sizeof msg, "%s:%s: %s", role, rel, strerror(-fd));
        ip_failed(res, rel, role, fd == -ENOENT ? "source_missing" : "read_error", msg);
        free(dir);
        return;
    }
    struct stat before, after;
    uint8_t sha[32];
    int64_t size = 0;
    /* One sequential read: the hash, and with an originals cap the copy for the cache. */
    static unsigned seq;
    char tmp[64] = "";
    int tfd = -1, hr;
    if (fstat(fd, &before) != 0) hr = -IM_E_IO;
    else if (oc->cap > 0 && (tfd = im_mkdirs_in_mode(a->cache_dir, "tmp", "", 0700)) >= 0) {
        snprintf(tmp, sizeof tmp, "reconcile-%ld-%u", (long)getpid(), __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED));
        hr = im_copy_hash(fd, tfd, tmp, before.st_size, sha, &size, job);
        if (hr != 0) tmp[0] = 0; /* (im_copy_hash removed it) */
    } else {
        hr = im_hash_fd(fd, sha, &size, NULL);
    }
    if (hr != 0 || size == 0) {
        if (tmp[0]) unlinkat(tfd, tmp, 0);
        if (tfd >= 0) close(tfd);
        close(fd);
        free(dir);
        if (hr == 0) { ip_damaged(res, rel, role, "empty", 0); return; } /* damaged, empty: never catalogued */
        snprintf(msg, sizeof msg, "%s:%s cannot be read", role, rel);
        ip_failed(res, rel, role, "read_error", msg);
        return;
    }
    int cached = tmp[0] && size == before.st_size ? ip_cache_original(a, oc, tfd, tmp, sha, name, size) : 0;
    if (tmp[0] && !cached) unlinkat(tfd, tmp, 0);
    if (tfd >= 0) close(tfd);
    sidecar sc;
    read_sidecar(root, rel, sha, &sc);
    if (sc.present && !sc.usable) im_log("add in place: %s:%s: the sidecar beside it was not used (%s)", role, rel, sc.problem);
    int fmt = im_format_of(name);
    im_meta m;
    int has_emb = 0;
    im_go_describe(a, fd, fmt, sha, &m, &has_emb);
    int changed = fstat(fd, &after) != 0 || after.st_size != before.st_size || im_mtime_ns(&after) != im_mtime_ns(&before) ||
                  after.st_size != size;
    close(fd);
    if (changed) {
        snprintf(msg, sizeof msg, "%s:%s changed while it was read", role, rel);
        ip_failed(res, rel, role, "source_changed", msg);
        sidecar_free(&sc);
        free(dir);
        return;
    }
    ip_record(a, role, rel, dir, name, sha, size, fmt, &m, has_emb, &sc, cached, res);
    sidecar_free(&sc);
    free(dir);
}

/* ---- add in place on an okdisk:// root (fsx OKDisk volume: Walk, Fetch) --------------------------
 *
 * The same adoptFile over the authorized endpoint, through an od_client carrying this library's
 * identity (the server checks the marker on every call). Nothing on the root is ever written,
 * renamed or removed: walk, verified downloads and the sidecar read only. Each original is
 * fetched once into CACHE/tmp (cataloguer.fetch): the client hashes every byte and refuses a
 * length or SHA-256 that differs from the server's, so the asset's sha is the file's. The local
 * temp copy feeds the first decode and becomes the cache's copy when the originals cap has room;
 * otherwise it is removed. */

typedef struct ipsink {
    int fd;
    ok_job *job;
} ipsink;

static int ip_sink(void *arg, const void *data, size_t len) {
    ipsink *k = arg;
    if (ok_job_cancelled(k->job)) { errno = ECANCELED; return -1; }
    const char *p = data;
    while (len) {
        ssize_t w = write(k->fd, p, len);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { if (w == 0) errno = EIO; return -1; }
        p += w;
        len -= (size_t)w;
    }
    return 0;
}

/* What an od error of a file means for the job: IP_OD_FILE (a failed entry), IP_OD_OFFLINE (the
 * job stops: root_offline, as rootErr), IP_OD_CANCEL. */
enum { IP_OD_DONE, IP_OD_FILE, IP_OD_OFFLINE, IP_OD_CANCEL };

static int ip_od_fail(ipres *res, ok_job *job, od_client *c, od_err e, const char *role, const char *rel, const char *what) {
    if (ok_job_cancelled(job)) return IP_OD_CANCEL;
    if (od_err_class(e) == OD_CLASS_OFFLINE) {
        im_log("add in place: %s:%s: %s: %s", role, rel, what, od_strerror(e));
        return IP_OD_OFFLINE;
    }
    char msg[PATH_MAX + 200];
    const char *d = od_last_detail(c);
    snprintf(msg, sizeof msg, "%s:%s: %s: %s%s%.80s", role, rel, what, od_strerror(e), d && d[0] ? ": " : "", d ? d : "");
    const char *code = e == OD_ENOENT ? "source_missing" : od_err_class(e) == OD_CLASS_RETRYABLE ? "io_error" : "read_error";
    ip_failed(res, rel, role, code, msg);
    return IP_OD_FILE;
}

/* readSidecar over OKDisk: missing is none, an offline or retryable error is the file's error,
 * any other (too large, refused) is "unreadable". IP_OD_DONE or as ip_od_fail. */
static int read_sidecar_od(od_client *c, ok_job *job, const char *role, const char *rel, const uint8_t sha[32], sidecar *sc,
                           ipres *res) {
    memset(sc, 0, sizeof *sc);
    sc->problem = "";
    char *srel = im_printf("%s.okp", rel);
    if (!srel) { ip_failed(res, rel, role, "internal_error", "out of memory"); return IP_OD_FILE; }
    void *data = NULL;
    size_t len = 0;
    od_err e = od_rel_valid(srel) ? od_get_mem(c, srel, 4 << 20, &data, &len, NULL) : OD_EBADPATH;
    free(srel);
    if (e == OD_ENOENT) return IP_OD_DONE;
    if (e != OD_OK) {
        free(data);
        od_class k = od_err_class(e);
        if (k == OD_CLASS_OFFLINE || k == OD_CLASS_RETRYABLE || e == OD_ECANCELED)
            return ip_od_fail(res, job, c, e, role, rel, "its sidecar");
        sc->present = 1;
        sc->problem = "unreadable";
        return IP_OD_DONE;
    }
    parse_sidecar(data ? data : "", len, sha, sc);
    free(data);
    return IP_OD_DONE;
}

static int ip_adopt_od(app *a, ipcache *oc, ok_job *job, od_client *c, const char *role, const char *rel, ipres *res) {
    const char *slash = strrchr(rel, '/');
    char msg[PATH_MAX + 160];
    if (!slash) {
        snprintf(msg, sizeof msg, "%s:%s is at the top of the root; photos live in folders", role, rel);
        ip_failed(res, rel, role, "bad_request", msg);
        return IP_OD_FILE;
    }
    char *dir = strndup(rel, (size_t)(slash - rel));
    const char *name = slash + 1;
    int64_t known = 0;
    int found = 0;
    pthread_mutex_lock(&a->mu);
    int rc = im_q_int(a->db, &known, &found, "SELECT id FROM assets WHERE tier = ?1 AND stored_path = ?2", "tt", role, rel);
    pthread_mutex_unlock(&a->mu);
    if (rc != SQLITE_OK || !dir) {
        ip_failed(res, rel, role, "internal_error", "the catalog cannot be read");
        free(dir);
        return IP_OD_FILE;
    }
    if (found) { res->known++; free(dir); return IP_OD_DONE; }
    static unsigned seq;
    char tmp[64];
    snprintf(tmp, sizeof tmp, "reconcile-%ld-od%u", (long)getpid(), __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED));
    int tfd = im_mkdirs_in_mode(a->cache_dir, "tmp", "", 0700);
    int fd = tfd >= 0 ? openat(tfd, tmp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600) : -1;
    if (fd < 0) {
        snprintf(msg, sizeof msg, "%s:%s: the cache's temp directory: %s", role, rel, strerror(errno));
        ip_failed(res, rel, role, "internal_error", msg);
        if (tfd >= 0) close(tfd);
        free(dir);
        return IP_OD_FILE;
    }
    uint8_t sha[32];
    int64_t size = 0;
    ipsink k = {.fd = fd, .job = job};
    od_err e = od_get_cb(c, rel, ip_sink, &k, sha, &size);
    if (e != OD_OK) {
        close(fd);
        unlinkat(tfd, tmp, 0);
        close(tfd);
        free(dir);
        return ip_od_fail(res, job, c, e, role, rel, "fetch");
    }
    if (size == 0) { /* damaged, empty: never catalogued */
        close(fd);
        unlinkat(tfd, tmp, 0);
        close(tfd);
        free(dir);
        ip_damaged(res, rel, role, "empty", 0);
        return IP_OD_DONE;
    }
    sidecar sc;
    int sr = read_sidecar_od(c, job, role, rel, sha, &sc, res);
    if (sr != IP_OD_DONE) {
        sidecar_free(&sc);
        close(fd);
        unlinkat(tfd, tmp, 0);
        close(tfd);
        free(dir);
        return sr;
    }
    if (sc.present && !sc.usable) im_log("add in place: %s:%s: the sidecar beside it was not used (%s)", role, rel, sc.problem);
    int fmt = im_format_of(name);
    im_meta m;
    int has_emb = 0;
    struct stat st;
    int ok = fstat(fd, &st) == 0 && st.st_size == size && lseek(fd, 0, SEEK_SET) == 0;
    if (ok) im_go_describe(a, fd, fmt, sha, &m, &has_emb);
    close(fd);
    if (!ok) {
        unlinkat(tfd, tmp, 0);
        close(tfd);
        snprintf(msg, sizeof msg, "%s:%s: the local copy is not the fetched file", role, rel);
        ip_failed(res, rel, role, "internal_error", msg);
        sidecar_free(&sc);
        free(dir);
        return IP_OD_FILE;
    }
    /* cache.Contains, else cache.Adopt when the cap has room (removes the temp copy either way) */
    int cached = ip_cache_original(a, oc, tfd, tmp, sha, name, size);
    close(tfd);
    ip_record(a, role, rel, dir, name, sha, size, fmt, &m, has_emb, &sc, cached, res);
    sidecar_free(&sc);
    free(dir);
    return IP_OD_DONE;
}

typedef struct ipodw {
    ipw *w;
    int role;
    int oom;
} ipodw;

static int ipw_add(ipw *w, int role, char *r) {
    if (w->n == w->cap) {
        size_t cap = w->cap ? w->cap * 2 : 64;
        ipf *nv = realloc(w->v, cap * sizeof *nv);
        if (!nv) { free(r); return -1; }
        w->v = nv;
        w->cap = cap;
    }
    w->v[w->n].role = role;
    w->v[w->n++].rel = r;
    return 0;
}

static int ip_od_walk_fn(void *arg, const char *rel, int64_t size, int64_t mtime) {
    (void)size;
    (void)mtime;
    ipodw *o = arg;
    if (ok_job_cancelled(o->w->job)) return 1;
    if (od_is_part_name(rel)) return 0; /* fsx.IsPartName */
    char *r = im_strdup(rel);
    if (!r || ipw_add(o->w, o->role, r) != 0) { o->oom = 1; return 1; }
    return 0;
}

int im_go_inplace_job(ok_job *job, void *arg) {
    const im_jobarg *ja = arg;
    int mask = ja->text[0] - '0';
    const char *folder = ja->text[0] ? ja->text + 1 : "";
    app *a = G.a;
    ipres res;
    ipcache oc = {.cap = im_go_setting(a, "$.cache.originals_cap_bytes", 0)};
    memset(&res, 0, sizeof res);
    ipw w = {.job = job};
    char roots[2][PATH_MAX] = {"", ""};
    od_client *ods[2] = {NULL, NULL};
    int cancel = 0, failed = 0;
    char why[PATH_MAX + 96] = "";
    ok_job_progress(job, 0, 0, "walking the folder");
    for (int t = 0; t < 2 && !cancel && !failed; t++) {
        if (!(mask & (1 << t))) continue;
        app_root r;
        if (app_root_get(a, go_roles[t], &r) != 0 || r.state != APP_ROOT_ONLINE || (!r.okdisk && !r.dir[0])) {
            snprintf(why, sizeof why, "root_offline: the %s root is offline", go_roles[t]);
            failed = 1;
            break;
        }
        if (r.okdisk) {
            /* an authorized okdisk:// root: a client with this library's identity and role */
            char err[200];
            ods[t] = app_root_okdisk(a, go_roles[t], err, sizeof err);
            od_err oe = ods[t] ? od_online(ods[t]) : OD_EOFFLINE;
            if (oe != OD_OK) {
                im_log("add in place: the %s root: %s", go_roles[t], ods[t] ? od_strerror(oe) : err);
                snprintf(why, sizeof why, "root_offline: the %s root is offline", go_roles[t]);
                failed = 1;
                break;
            }
            ipodw o = {.w = &w, .role = t};
            oe = od_walk(ods[t], folder, ip_od_walk_fn, &o);
            if (oe == OD_ESTOPPED && !o.oom) {
                cancel = 1;
            } else if (oe == OD_ENOENT && *folder) {
                im_log("add in place: the %s root has no folder \"%s\"", go_roles[t], folder);
            } else if (oe != OD_OK) {
                if (od_err_class(oe) == OD_CLASS_OFFLINE)
                    snprintf(why, sizeof why, "root_offline: the %s root is %s", go_roles[t], oe == OD_ESTALLED ? "stalled" : "offline");
                else
                    snprintf(why, sizeof why, "io_error: the %s root: %s", go_roles[t], o.oom ? "out of memory" : od_strerror(oe));
                failed = 1;
            }
            continue;
        }
        snprintf(roots[t], sizeof roots[t], "%s", r.dir);
        int dfd = app_open_beneath(r.dir, folder, 'd');
        if (dfd == -ENOENT && *folder) {
            im_log("add in place: the %s root has no folder \"%s\"", go_roles[t], folder);
            continue;
        }
        if (dfd < 0) {
            snprintf(why, sizeof why, "io_error: the %s root: %s: %s", go_roles[t], *folder ? folder : ".", strerror(-dfd));
            failed = 1;
            break;
        }
        int wr = ip_walk(&w, t, dfd, folder);
        if (wr == -2) cancel = 1;
        else if (wr != 0) { snprintf(why, sizeof why, "io_error: the %s root cannot be walked", go_roles[t]); failed = 1; }
    }
    /* the photos: no part file, ignored name or sidecar */
    size_t k = 0;
    for (size_t i = 0; i < w.n; i++) {
        if (ignored_rel(w.v[i].rel) || is_sidecar(w.v[i].rel)) free(w.v[i].rel);
        else w.v[k++] = w.v[i];
    }
    w.n = k;
    if (w.n) qsort(w.v, w.n, sizeof *w.v, by_ipf);
    /* places the catalog or a live operation accounts for are known without reading them */
    char **places = NULL;
    size_t np = 0, pcap = 0;
    if (!cancel && !failed) {
        pthread_mutex_lock(&a->mu);
        sqlite3_stmt *st = NULL;
        int rc = sqlite3_prepare_v2(a->db,
            "SELECT tier, stored_path FROM assets WHERE copy_of IS NULL AND tier <> ''"
            " UNION ALL SELECT ifnull(src_root, ''), ifnull(src, '') FROM ops WHERE state IN ('queued','running','retrying','blocked')"
            " UNION ALL SELECT ifnull(dst_root, ''), ifnull(dst, '') FROM ops WHERE state IN ('queued','running','retrying','blocked')",
            -1, &st, NULL);
        while (rc == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
            if (np == pcap) {
                pcap = pcap ? pcap * 2 : 256;
                char **nv = realloc(places, pcap * sizeof *nv);
                if (!nv) { rc = SQLITE_NOMEM; break; }
                places = nv;
            }
            const char *t0 = (const char *)sqlite3_column_text(st, 0), *t1 = (const char *)sqlite3_column_text(st, 1);
            char *e = im_printf("%s\n%s", t0 ? t0 : "", t1 ? t1 : "");
            if (!e) { rc = SQLITE_NOMEM; break; }
            places[np++] = e;
        }
        sqlite3_finalize(st);
        pthread_mutex_unlock(&a->mu);
        if (rc != SQLITE_OK) { snprintf(why, sizeof why, "internal_error: the catalog cannot be read"); failed = 1; }
    }
    for (size_t i = 0; i < w.n && !cancel && !failed; i++) {
        if (ok_job_cancelled(job)) { cancel = 1; break; }
        ok_job_progress(job, (unsigned)i, (unsigned)w.n, w.v[i].rel);
        const char *role = go_roles[w.v[i].role];
        char *key = im_printf("%s\n%s", role, w.v[i].rel);
        int place = 0;
        for (size_t j = 0; key && j < np && !place; j++) place = strcmp(places[j], key) == 0;
        free(key);
        if (place) { res.known++; continue; }
        if (!ods[w.v[i].role]) {
            ip_adopt(a, &oc, job, roots[w.v[i].role], role, w.v[i].rel, &res);
            continue;
        }
        int o = ip_adopt_od(a, &oc, job, ods[w.v[i].role], role, w.v[i].rel, &res);
        if (o == IP_OD_CANCEL) {
            cancel = 1;
        } else if (o == IP_OD_OFFLINE) {
            snprintf(why, sizeof why, "root_offline: the %s root is offline", role);
            failed = 1;
        }
    }
    for (int t = 0; t < 2; t++)
        if (ods[t]) od_close(ods[t]);
    for (size_t j = 0; j < np; j++) free(places[j]);
    free(places);
    unsigned total = (unsigned)w.n;
    for (size_t i = 0; i < w.n; i++) free(w.v[i].rel);
    free(w.v);
    im_jb b = {0};
    im_jb_fmt(&b, "{\"added\":%ld,\"known\":%ld,\"damaged\":[", res.added, res.known);
    if (res.dmg.n) im_jb_rawn(&b, res.dmg.p, res.dmg.n);
    im_jb_raw(&b, "],\"failed\":[");
    if (res.fl.n) im_jb_rawn(&b, res.fl.p, res.fl.n);
    im_jb_raw(&b, "]}");
    char counts[200];
    snprintf(counts, sizeof counts, "{\"added\":%ld,\"known\":%ld,\"damaged_count\":%ld,\"failed_count\":%ld,\"truncated\":true}",
             res.added, res.known, res.n_dmg, res.n_fail);
    if (failed) {
        im_log("add in place: %s", why);
        ok_job_progress(job, 0, total, why);
    } else {
        im_job_result(job, total, total, im_jb_cstr(&b), counts);
        im_log("add in place: %ld added, %ld known, %ld damaged, %ld failed", res.added, res.known, res.n_dmg, res.n_fail);
        app_jobs_publish(a->jobs, "folders", "{\"reason\":\"counts\"}");
    }
    im_jb_free(&b);
    im_jb_free(&res.dmg);
    im_jb_free(&res.fl);
    im_job_done_inplace(ja->gen);
    return failed ? -1 : cancel ? 1 : 0;
}

