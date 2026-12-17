/* dev_export.c - POST /api/export, the export job, output naming and export presets (API.md
 * 6.6), after internal/develop/{export,export_batch,export_names,export_presets}.go.
 *
 * A native root confines every export to ROOT/export: dest must be that directory or below it
 * (otherwise 400 bad_request, param dest). Destination folders are created and opened one
 * component at a time from ROOT/export without following symlinks, and outputs are published
 * with linkat/renameat relative to that directory, so nothing outside the root is touched.
 * An existing Go library has no ROOT/export: dest is any directory outside STATE, CACHE, temp and
 * the local roots, as okphotosd (open_dest_go; native/EXISTING.md "Develop"). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dev_internal.h"
#include "lib_filter.h"
#include "wire_jobs.h"

#include "plat.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_EXPORT_IDS   50000
#define MAX_NAME_TMPL    200
#define MAX_CUSTOM       100
#define MAX_FILENAME     255
#define MAX_FILES        1000
#define SETTING_PRESETS  "export.presets"

/* ---- naming (export_presets.go) --------------------------------------------------------- */

enum { NP_LIT, NP_ORIG, NP_CUSTOM, NP_DATE, NP_DATEC, NP_SEQ };

typedef struct npart {
    int  kind, pad;
    char text[MAX_NAME_TMPL * 4 + 1];
} npart;

typedef struct naming {
    char  tmpl[MAX_NAME_TMPL * 4 + 1];
    char  custom[MAX_CUSTOM * 4 + 1];
    long long seq_start, seq_pad;
    npart *parts;
    size_t nparts;
} naming;

static void naming_free(naming *n)
{
    if (n) free(n->parts);
}

static int has_sep(const char *s)
{
    return strchr(s, '/') || strchr(s, '\\');
}

static void trim_space(char *s)
{
    size_t n = strlen(s), i = 0;
    while (n && (s[n - 1] == ' ' || (s[n - 1] >= '\t' && s[n - 1] <= '\r'))) s[--n] = '\0';
    while (s[i] == ' ' || (s[i] >= '\t' && s[i] <= '\r')) i++;
    memmove(s, s + i, n - i + 1);
}

/* validateExportFilename: NULL when name is a safe single file name, else the reason. */
static const char *bad_filename(const char *name)
{
    size_t n = strlen(name);
    if (!n || !dj_utf8_valid(name, n)) return "exported filename must be non-empty valid UTF-8";
    if (n > MAX_FILENAME) return "exported filename exceeds 255 bytes";
    if (name[0] == '.') return "exported filename must not be '.', '..' or start with '.'";
    if (has_sep(name) || dv_has_control(name)) return "exported filename contains disallowed characters";
    return NULL;
}

static void date_parts(const char *cap, const char *imp, char dash[11], char compact[9])
{
    const char *src[2] = {cap, imp};
    for (int k = 0; k < 2; k++) {
        const char *r = src[k];
        if (!r || strlen(r) < 10 || r[4] != '-' || r[7] != '-') continue;
        int ok = 1;
        for (int i = 0; i < 10; i++)
            if (i != 4 && i != 7 && (r[i] < '0' || r[i] > '9')) ok = 0;
        if (!ok) continue;
        memcpy(dash, r, 10);
        dash[10] = '\0';
        snprintf(compact, 9, "%.4s%.2s%.2s", r, r + 5, r + 8);
        return;
    }
    strcpy(dash, "undated");
    strcpy(compact, "undated");
}

/* The output name of an asset (naming.render). 0, or -1 with *why. */
static int naming_render(const naming *n, const char *name, const char *cap, const char *imp, long long seq,
                         const char *ext, char *out, size_t cap_out, const char **why)
{
    ds          d   = {0};
    const char *dot = strrchr(name, '.');
    size_t      sl  = dot ? (size_t)(dot - name) : strlen(name);
    char        dash[11], compact[9];
    date_parts(cap, imp, dash, compact);
    for (size_t i = 0; i < n->nparts; i++) {
        const npart *p = &n->parts[i];
        switch (p->kind) {
        case NP_LIT: ds_puts(&d, p->text); break;
        case NP_ORIG: ds_putn(&d, name, sl); break;
        case NP_CUSTOM: ds_puts(&d, n->custom); break;
        case NP_DATE: ds_puts(&d, dash); break;
        case NP_DATEC: ds_puts(&d, compact); break;
        case NP_SEQ: ds_printf(&d, "%0*lld", (int)(p->pad ? p->pad : n->seq_pad), seq); break;
        }
    }
    if (!ds_cstr(&d)) {
        *why = "out of memory";
        return -1;
    }
    trim_space(d.p);
    *why = NULL;
    if (!*d.p) *why = "naming template rendered an empty filename";
    else if (d.p[0] == '.') *why = "exported filename must not be '.', '..' or start with '.'";
    else if (has_sep(d.p)) *why = "exported filename must not contain path separators";
    else if (dv_has_control(d.p)) *why = "exported filename must not contain control characters";
    if (!*why && snprintf(out, cap_out, "%s%s", d.p, ext) >= (int)cap_out) *why = "exported filename exceeds 255 bytes";
    if (!*why) *why = bad_filename(out);
    ds_free(&d);
    return *why ? -1 : 0;
}

static int naming_parts(ok_response *res, naming *n)
{
    const char *t = n->tmpl;
    size_t      cap = 0;
    while (*t) {
        const char *open = strchr(t, '{'), *close = strchr(t, '}');
        if (close && (!open || close < open)) return dv_bad(res, "naming", "unexpected '}' in naming template"), -1;
        if (n->nparts + 2 > cap) {
            cap      = cap ? cap * 2 : 8;
            npart *p = realloc(n->parts, cap * sizeof *p);
            if (!p) return dv_internal(res), -1;
            n->parts = p;
        }
        if (!open) {
            npart *p = &n->parts[n->nparts++];
            p->kind  = NP_LIT;
            snprintf(p->text, sizeof p->text, "%s", t);
            break;
        }
        if (open > t) {
            npart *p = &n->parts[n->nparts++];
            p->kind  = NP_LIT;
            snprintf(p->text, sizeof p->text, "%.*s", (int)(open - t), t);
        }
        const char *end = strchr(open + 1, '}');
        if (!end) return dv_bad(res, "naming", "unclosed '{' in naming template"), -1;
        char tok[MAX_NAME_TMPL * 4 + 1];
        snprintf(tok, sizeof tok, "%.*s", (int)(end - open - 1), open + 1);
        if (strchr(tok, '{')) return dv_bad(res, "naming", "nested '{' in naming template"), -1;
        npart *p = &n->parts[n->nparts++];
        memset(p, 0, sizeof *p);
        if (!strcmp(tok, "original")) p->kind = NP_ORIG;
        else if (!strcmp(tok, "custom")) p->kind = NP_CUSTOM;
        else if (!strcmp(tok, "date")) p->kind = NP_DATE;
        else if (!strcmp(tok, "date:YYYYMMDD")) p->kind = NP_DATEC;
        else if (!strcmp(tok, "seq")) p->kind = NP_SEQ;
        else if (!strncmp(tok, "seq:", 4)) {
            if (strlen(tok) == 5 && tok[4] >= '1' && tok[4] <= '6') p->kind = NP_SEQ, p->pad = tok[4] - '0';
            else return dv_bad(res, "naming", "invalid sequence token {%s}: padding must be 1 to 6", tok), -1;
        } else {
            return dv_bad(res, "naming",
                          "unknown naming token {%s}; allowed: {original}, {custom}, {date}, {date:YYYYMMDD}, {seq}", tok),
                   -1;
        }
        t = end + 1;
    }
    return 0;
}

/* Reads and compiles a naming object (parseExportNaming). obj NULL gives the defaults. */
static int naming_parse(ok_response *res, const dj *obj, const char *ext, naming *n)
{
    static const char *const allowed[] = {"template", "custom_text", "seq_start", "seq_pad", NULL};
    memset(n, 0, sizeof *n);
    strcpy(n->tmpl, "{original}");
    n->seq_start = 1;
    n->seq_pad   = 3;
    const dj *t = NULL, *c = NULL;
    if (obj) {
        if (dv_f_known(res, obj, "naming.", allowed) < 0 || dv_f_str(res, obj, "naming.", "template", &t) < 0 ||
            dv_f_str(res, obj, "naming.", "custom_text", &c) < 0 ||
            dv_f_int(res, obj, "naming.", "seq_start", &n->seq_start) < 0 ||
            dv_f_int(res, obj, "naming.", "seq_pad", &n->seq_pad) < 0)
            return -1;
    }
    long tr = t ? dj_utf8_count(t->s, t->slen) : 0, cr = c ? dj_utf8_count(c->s, c->slen) : 0;
    if (tr < 0 || tr > MAX_NAME_TMPL || (t && strlen(t->s) != t->slen))
        return dv_bad(res, "naming", "naming template must be valid UTF-8 and at most 200 characters"), -1;
    if (t && t->slen) snprintf(n->tmpl, sizeof n->tmpl, "%s", t->s);
    if (dv_has_control(n->tmpl)) return dv_bad(res, "naming", "naming template must not contain control characters"), -1;
    if (has_sep(n->tmpl))
        return dv_bad(res, "naming", "naming template must not contain path separators (/ or \\)"), -1;
    if (cr < 0 || cr > MAX_CUSTOM || (c && strlen(c->s) != c->slen))
        return dv_bad(res, "custom_text", "custom_text must be valid UTF-8 and at most 100 characters"), -1;
    if (c) snprintf(n->custom, sizeof n->custom, "%s", c->s);
    if (dv_has_control(n->custom)) return dv_bad(res, "custom_text", "custom_text must not contain control characters"), -1;
    if (has_sep(n->custom))
        return dv_bad(res, "custom_text", "custom_text must not contain path separators (/ or \\)"), -1;
    if (n->seq_start < 1 || n->seq_start > 999999) return dv_bad(res, "seq_start", "seq_start must be from 1 to 999999"), -1;
    if (n->seq_pad < 1 || n->seq_pad > 6) return dv_bad(res, "seq_pad", "seq_pad must be from 1 to 6"), -1;
    if (naming_parts(res, n) < 0) {
        naming_free(n);
        return -1;
    }
    /* A realistic sample, so empty names, "." or hidden names fail up front. */
    char        out[1024];
    const char *why;
    if (naming_render(n, "L1000001.DNG", "2026-10-14T12:00:00", "", n->seq_start, ext && *ext ? ext : ".jpg", out,
                      sizeof out, &why) < 0) {
        int only_custom = 0;
        char tc[sizeof n->custom];
        snprintf(tc, sizeof tc, "%s", n->custom);
        trim_space(tc);
        if (!*tc) {
            only_custom = 0;
            int other   = 0;
            for (size_t i = 0; i < n->nparts; i++) {
                if (n->parts[i].kind == NP_CUSTOM) only_custom = 1;
                else if (n->parts[i].kind == NP_LIT) {
                    char lt[sizeof n->parts[i].text];
                    snprintf(lt, sizeof lt, "%s", n->parts[i].text);
                    trim_space(lt);
                    if (*lt) other = 1;
                } else other = 1;
            }
            if (other) only_custom = 0;
        }
        naming_free(n);
        return dv_bad(res, only_custom ? "custom_text" : "naming", "%s", why), -1;
    }
    return 0;
}

static void naming_json(ds *d, const naming *n)
{
    ds_puts(d, "{\"template\":");
    ds_jstrz(d, n->tmpl);
    ds_puts(d, ",\"custom_text\":");
    ds_jstrz(d, n->custom);
    ds_printf(d, ",\"seq_start\":%lld,\"seq_pad\":%lld}", n->seq_start, n->seq_pad);
}

/* ---- options (export.go exportOptions) -------------------------------------------------- */

typedef struct xopts {
    char      dest[PATH_MAX]; /* cleaned absolute path                                         */
    char      rel[PATH_MAX];  /* below ROOT/export, "" for the directory itself                */
    char      fmt[8];
    const char *ext;
    int       format;
    long long quality, long_edge;
    char      subsampling[4], colorspace[8], sharpen[8], metadata[8], on_conflict[8];
    int       gpu, reencode;
    int       has_naming;
    naming    nm;
} xopts;

/* filepath.Clean of an absolute path. */
static int clean_abs(const char *in, char *out, size_t cap)
{
    if (in[0] != '/') return -1;
    size_t o = 0;
    out[o++] = '/';
    const char *p = in;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *e = strchr(p, '/');
        size_t      n = e ? (size_t)(e - p) : strlen(p);
        if (n == 1 && p[0] == '.') {
        } else if (n == 2 && p[0] == '.' && p[1] == '.') {
            if (o > 1) {
                o--;
                while (o > 1 && out[o - 1] != '/') o--;
                if (o > 1) o--;
            }
        } else {
            if (o > 1) out[o++] = '/';
            if (o + n + 1 >= cap) return -1;
            memcpy(out + o, p, n);
            o += n;
        }
        p += n;
    }
    out[o] = '\0';
    return 0;
}

static int path_within(const char *p, const char *dir)
{
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/') n--;
    return n > 0 && strncmp(p, dir, n) == 0 && (p[n] == '\0' || p[n] == '/' || n == 1);
}

/* m.exclude of the Go daemon (develop.Register): the state and cache directories and the
 * working, picked and backup roots (settings root.<role>; okdisk:// URIs are not directories).
 * 1 when dest is one of them or below one. Takes a->mu briefly: call without it. */
static int dest_excluded(app *a, const char *dest)
{
    if (!a) return 0;
    if ((a->state_dir && path_within(dest, a->state_dir)) || (a->cache_dir && path_within(dest, a->cache_dir))) return 1;
    int hit = 0;
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st = NULL;
    if (a->db && sqlite3_prepare_v2(a->db,
                                    "SELECT value FROM settings WHERE key IN ('root.working', 'root.picked', 'root.backup')"
                                    " AND value <> '' AND value NOT LIKE 'okdisk://%'",
                                    -1, &st, NULL) == SQLITE_OK)
        while (!hit && sqlite3_step(st) == SQLITE_ROW) {
            const char *v = (const char *)sqlite3_column_text(st, 0);
            char        c[PATH_MAX];
            if (v && v[0] == '/' && clean_abs(v, c, sizeof c) == 0) hit = path_within(dest, c);
        }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&a->mu);
    return hit;
}

/* ---- an existing Go library (app.h "Layouts") ------------------------------------------- */

/* The umask the process started with (cmd/okphotosd startUmask): main.c sets 077 for the
 * library's own files; exports are the user's files and get the permissions of the start umask
 * (develop.Options ExportFileMode 0666 &^ umask, ExportDirMode 0777 &^ umask) in a Go layout. */
static mode_t start_umask = 022;
__attribute__((constructor)) static void record_start_umask(void)
{
    mode_t m = umask(022);
    umask(m);
    start_umask = m;
}

/* The directories an export of a Go layout may not write into: develop.Register's m.exclude
 * (STATE, CACHE, the local working/picked/backup roots of config.json) plus, as a native
 * addition, the temp directory and the shared previews root. Paths as configured and as
 * resolved (app_root_get); dev/ino of those that exist. */
typedef struct xexcl {
    char  path[12][PATH_MAX];
    size_t np;
    dev_t dev[12];
    ino_t ino[12];
    size_t ni;
} xexcl;

static void excl_add(xexcl *x, const char *p)
{
    if (!p || p[0] != '/' || x->np >= 12) return;
    if (clean_abs(p, x->path[x->np], sizeof x->path[x->np]) == 0) x->np++;
    struct stat st;
    if (x->ni < 12 && stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
        x->dev[x->ni] = st.st_dev;
        x->ino[x->ni] = st.st_ino;
        x->ni++;
    }
}

static int excl_load(app *a, xexcl *x)
{
    memset(x, 0, sizeof *x);
    excl_add(x, a->state_dir);
    excl_add(x, a->cache_dir);
    excl_add(x, a->temp_dir);
    static const char *const roles[] = {"working", "picked", "backup", "previews"};
    app_root *r = malloc(sizeof *r);
    if (!r) return -1;
    for (size_t i = 0; i < 4; i++) {
        if (app_root_get(a, roles[i], r) != 0 || r->okdisk || !r->path[0]) continue;
        excl_add(x, r->path);
        if (r->dir[0] && strcmp(r->dir, r->path) != 0 && x->np < 12 &&
            clean_abs(r->dir, x->path[x->np], sizeof x->path[x->np]) == 0)
            x->np++;
    }
    free(r);
    return 0;
}

static int excl_hit_path(const xexcl *x, const char *dest)
{
    for (size_t i = 0; i < x->np; i++)
        if (path_within(dest, x->path[i])) return 1;
    return 0;
}

/* 1 when the directory fd or any directory above it (walking "..", so however it was reached:
 * symlinks, bind mounts) is an excluded directory; 0 when none is; -1 on an error. */
static int excl_hit_fd(const xexcl *x, int fd)
{
    int cur = dup(fd);
    if (cur < 0) return -1;
    for (int depth = 0; depth < 4096; depth++) {
        struct stat st, up;
        if (fstat(cur, &st) != 0) break;
        for (size_t i = 0; i < x->ni; i++)
            if (st.st_dev == x->dev[i] && st.st_ino == x->ino[i]) {
                close(cur);
                return 1;
            }
        int p = openat(cur, "..", APP_O_SEARCH | O_CLOEXEC); /* search permission only */
        if (p < 0 || fstat(p, &up) != 0) {
            if (p >= 0) close(p);
            break;
        }
        close(cur);
        cur = p;
        if (up.st_dev == st.st_dev && up.st_ino == st.st_ino) { /* "/" */
            close(cur);
            return 0;
        }
    }
    close(cur);
    return -1;
}

static int dest_bad_excluded(ok_response *res)
{
    return dv_bad(res, "dest", "dest must not be inside a storage root, the state or the cache directory");
}

/* Go layout: export.go makeDest on dest itself (os.MkdirAll, symlinks followed as Go does),
 * except that every directory is opened and created one component at a time from "/" and
 * checked before anything is created in it and at the end: neither it nor any directory above
 * it may be an excluded one (400 as exportOptions), so a symlink or a bind mount into STATE, CACHE
 * or a root is refused, never written. Created directories get 0777 &^ the start umask (Go's
 * ExportDirMode). The directory fd, or -1 after answering. */
static int open_dest_go(app *a, ok_response *res, const xopts *o)
{
    xexcl *x = malloc(sizeof *x);
    if (!x || excl_load(a, x) != 0) {
        free(x);
        return dv_internal(res), -1;
    }
    int  fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC), hit = 0;
    char rel[PATH_MAX];
    snprintf(rel, sizeof rel, "%s", o->rel);
    char *save = NULL;
    for (char *c = strtok_r(rel, "/", &save); c && fd >= 0 && !hit; c = strtok_r(NULL, "/", &save)) {
        int nfd = openat(fd, c, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (nfd < 0 && errno == ENOENT) {
            int h = excl_hit_fd(x, fd); /* about to create inside fd */
            if (h != 0) {
                hit = h;
                break;
            }
            if (mkdirat(fd, c, 0700) == 0) {
                nfd  = openat(fd, c, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (nfd >= 0 && fchmod(nfd, 0777 & ~start_umask) != 0) {
                    int e = errno;
                    close(nfd);
                    nfd   = -1;
                    errno = e;
                }
            } else if (errno == EEXIST) {
                nfd = openat(fd, c, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            }
        }
        int e = errno;
        close(fd);
        fd    = nfd;
        errno = e;
    }
    if (fd >= 0 && !hit) hit = excl_hit_fd(x, fd);
    free(x);
    if (hit) {
        if (fd >= 0) close(fd);
        if (hit > 0) return dest_bad_excluded(res), -1;
        return dv_error(res, 403, "fs_denied", "cannot check the destination folder", NULL), -1;
    }
    if (fd >= 0) return fd;
    char msg[PATH_MAX + 128];
    if (errno == ENOTDIR || errno == EEXIST) {
        snprintf(msg, sizeof msg, "%s is not a directory", o->dest);
        dv_error(res, 400, "fs_not_dir", msg, NULL);
    } else if (errno == EACCES || errno == EPERM || errno == EROFS) {
        snprintf(msg, sizeof msg, "cannot create or write %s", o->dest);
        dv_error(res, 403, "fs_denied", msg, NULL);
    } else {
        snprintf(msg, sizeof msg, "cannot create %s: %s", o->dest, strerror(errno));
        dv_error(res, 403, "fs_denied", msg, NULL);
    }
    return -1;
}

/* dest: absolute, cleaned, outside the directories Go excludes (same message), and inside
 * ROOT/export (a native root writes nowhere else). A Go layout has no ROOT/export: any other
 * absolute directory, as okphotosd (open_dest_go checks it again by inode). */
static int parse_dest(app *a, ok_response *res, const char *raw, xopts *o)
{
    if (!raw || dv_has_control(raw) || raw[0] != '/' || clean_abs(raw, o->dest, sizeof o->dest) < 0)
        return dv_bad(res, "dest", "dest must be an absolute path"), -1;
    if (a && a->layout == APP_LAYOUT_GO) {
        xexcl *x = malloc(sizeof *x);
        if (!x || excl_load(a, x) != 0) {
            free(x);
            return dv_internal(res), -1;
        }
        int hit = excl_hit_path(x, o->dest);
        free(x);
        if (hit) return dest_bad_excluded(res), -1;
        snprintf(o->rel, sizeof o->rel, "%s", o->dest + 1);
        return 0;
    }
    if (dest_excluded(a, o->dest))
        return dv_bad(res, "dest", "dest must not be inside a storage root, the state or the cache directory"), -1;
    char base[PATH_MAX];
    if (!a || !a->export_dir || snprintf(base, sizeof base, "%s", a->export_dir) >= (int)sizeof base)
        return dv_bad(res, "dest", "this library has no export directory"), -1;
    size_t bl = strlen(base);
    if (strncmp(o->dest, base, bl) != 0 || (o->dest[bl] != '\0' && o->dest[bl] != '/'))
        return dv_bad(res, "dest",
                      "dest must be inside the root's export directory %s (a native root never writes elsewhere)", base),
               -1;
    snprintf(o->rel, sizeof o->rel, "%s", o->dest[bl] ? o->dest + bl + 1 : "");
    return 0;
}

static int one_of(ok_response *res, const dj *body, const char *name, const char *def, char *out, size_t cap,
                  const char *const *allowed)
{
    const dj *v;
    if (dv_f_str(res, body, "", name, &v) < 0) return -1;
    const char *s = v ? v->s : def;
    for (const char *const *a = allowed; *a; a++)
        if (!strcmp(*a, s)) {
            snprintf(out, cap, "%s", s);
            return 0;
        }
    ds d = {0};
    for (const char *const *a = allowed; *a; a++) ds_printf(&d, "%s%s", a == allowed ? "" : ", ", *a);
    dv_bad(res, name, "%s must be one of %s", name, ds_cstr(&d) ? d.p : "");
    ds_free(&d);
    return -1;
}

static const char *const FORMATS[]  = {"jpeg", "tiff8", "tiff16", NULL};
static const char *const SUBSAMP[]  = {"444", "420", NULL};
static const char *const COLORSP[]  = {"srgb", NULL};
static const char *const SHARPENS[] = {"none", "screen", "print", NULL};
static const char *const METAS[]    = {"all", "no_gps", "none", NULL};
static const char *const CONFLICT[] = {"suffix", "skip", "replace", NULL};

/* Everything but dest and naming. */
static int parse_opts(ok_response *res, const dj *body, xopts *o)
{
    if (one_of(res, body, "format", "jpeg", o->fmt, sizeof o->fmt, FORMATS) < 0) return -1;
    o->format = !strcmp(o->fmt, "jpeg") ? OKP_EXPORT_JPEG : !strcmp(o->fmt, "tiff8") ? OKP_EXPORT_TIFF8 : OKP_EXPORT_TIFF16;
    o->ext    = o->format == OKP_EXPORT_JPEG ? ".jpg" : ".tif";
    o->quality = 90;
    int h;
    if ((h = dv_f_int(res, body, "", "quality", &o->quality)) < 0) return -1;
    if (h && (o->quality < 1 || o->quality > 100)) return dv_bad(res, "quality", "quality must be from 1 to 100"), -1;
    if (one_of(res, body, "subsampling", "420", o->subsampling, sizeof o->subsampling, SUBSAMP) < 0) return -1;
    o->long_edge = 0;
    if ((h = dv_f_int(res, body, "", "long_edge", &o->long_edge)) < 0) return -1;
    if (h && o->long_edge != 0 && (o->long_edge < 16 || o->long_edge > 65535))
        return dv_bad(res, "long_edge", "long_edge must be 0 or from 16 to 65535"), -1;
    if (one_of(res, body, "colorspace", "srgb", o->colorspace, sizeof o->colorspace, COLORSP) < 0 ||
        one_of(res, body, "sharpen", "screen", o->sharpen, sizeof o->sharpen, SHARPENS) < 0 ||
        one_of(res, body, "metadata", "all", o->metadata, sizeof o->metadata, METAS) < 0 ||
        one_of(res, body, "on_conflict", "suffix", o->on_conflict, sizeof o->on_conflict, CONFLICT) < 0)
        return -1;
    o->gpu      = 1;
    o->reencode = 0;
    if (dv_f_bool(res, body, "", "gpu", &o->gpu) < 0 || dv_f_bool(res, body, "", "reencode", &o->reencode) < 0) return -1;
    return 0;
}

/* Creates (mkdir -p) and opens o->rel below a->export_dir (ROOT/export) without following symlinks
 * (export.go makeDest: 403 fs_denied, 400 fs_not_dir). The directory fd, or -1 after answering. */
static int open_dest(app *a, ok_response *res, const xopts *o)
{
    if (a->layout == APP_LAYOUT_GO) return open_dest_go(a, res, o);
    const char *base = a->export_dir; /* checked by parse_dest */
    int fd = open(base, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT && mkdir(base, 0777) == 0)
        fd = open(base, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 && errno == ENOTDIR) {
        struct stat lst;
        if (lstat(base, &lst) == 0 && S_ISLNK(lst.st_mode)) errno = ELOOP;
    }
    char rel[PATH_MAX];
    snprintf(rel, sizeof rel, "%s", o->rel);
    char *save = NULL;
    for (char *c = strtok_r(rel, "/", &save); c && fd >= 0; c = strtok_r(NULL, "/", &save)) {
        int nfd = openat(fd, c, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd < 0 && errno == ENOENT) {
            if (mkdirat(fd, c, 0777) == 0 || errno == EEXIST)
                nfd = openat(fd, c, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        int e = nfd < 0 ? app_openat_dir_errno(fd, c, errno) : 0;
        close(fd);
        fd    = nfd;
        errno = e;
    }
    if (fd >= 0) return fd;
    char msg[PATH_MAX + 128];
    if (errno == ENOTDIR || errno == EEXIST) {
        snprintf(msg, sizeof msg, "%s is not a directory", o->dest);
        dv_error(res, 400, "fs_not_dir", msg, NULL);
    } else if (errno == ELOOP) {
        snprintf(msg, sizeof msg, "%s goes through a symbolic link, which a native root does not follow", o->dest);
        dv_error(res, 403, "fs_denied", msg, NULL);
    } else {
        snprintf(msg, sizeof msg, "cannot create or write %s", o->dest);
        dv_error(res, 403, "fs_denied", msg, NULL);
    }
    return -1;
}

/* ---- names in a destination (export_names.go) ------------------------------------------- */

typedef struct nentry {
    char *fold;
    char *orig; /* "" when ambiguous or published by an active export                        */
} nentry;

typedef struct xnames {
    struct xnames  *next;
    dev_t           dev;
    ino_t           ino;
    int             refs, scanned;
    pthread_mutex_t mu;
    nentry         *e;
    size_t          n, cap;
    struct { char *fold; long long next; } *ctr;
    size_t          nctr;
} xnames;

static pthread_mutex_t names_mu = PTHREAD_MUTEX_INITIALIZER;
static xnames         *names_all;

static nentry *names_find(xnames *x, const char *fold)
{
    for (size_t i = 0; i < x->n; i++)
        if (!strcmp(x->e[i].fold, fold)) return &x->e[i];
    return NULL;
}

static int names_put(xnames *x, char *fold, const char *orig)
{
    nentry *e = names_find(x, fold);
    if (e) {
        free(fold);
        free(e->orig);
        e->orig = strdup(orig);
        return e->orig ? 0 : -1;
    }
    if (x->n == x->cap) {
        size_t  nc = x->cap ? x->cap * 2 : 64;
        nentry *ne = realloc(x->e, nc * sizeof *ne);
        if (!ne) return free(fold), -1;
        x->e   = ne;
        x->cap = nc;
    }
    x->e[x->n].fold = fold;
    x->e[x->n].orig = strdup(orig);
    if (!x->e[x->n].orig) return free(fold), -1;
    x->n++;
    return 0;
}

static int has_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".tif"));
}

static xnames *names_open(int dirfd)
{
    struct stat st;
    if (fstat(dirfd, &st) != 0) return NULL;
    pthread_mutex_lock(&names_mu);
    xnames *x = names_all;
    for (; x; x = x->next)
        if (x->dev == st.st_dev && x->ino == st.st_ino) break;
    if (!x && (x = calloc(1, sizeof *x))) {
        x->dev = st.st_dev, x->ino = st.st_ino;
        pthread_mutex_init(&x->mu, NULL);
        x->next   = names_all;
        names_all = x;
    }
    if (x) x->refs++;
    pthread_mutex_unlock(&names_mu);
    if (!x) return NULL;
    pthread_mutex_lock(&x->mu);
    int ok = 1;
    if (!x->scanned) {
        int  dfd = dup(dirfd);
        DIR *d   = dfd >= 0 ? fdopendir(dfd) : NULL;
        if (!d) {
            if (dfd >= 0) close(dfd);
            ok = 0;
        } else {
            struct dirent *de;
            while (ok && (de = readdir(d))) {
                if (!has_ext(de->d_name)) continue;
                char *f = dv_fold(de->d_name);
                if (!f) {
                    ok = 0;
                    break;
                }
                ok = names_put(x, f, names_find(x, f) ? "" : de->d_name) == 0;
            }
            closedir(d);
            x->scanned = ok;
        }
    }
    pthread_mutex_unlock(&x->mu);
    if (!ok) return NULL; /* the reference stays: harmless, the entry is reused             */
    return x;
}

static void names_close(xnames *x)
{
    if (!x) return;
    pthread_mutex_lock(&names_mu);
    if (--x->refs == 0) {
        for (xnames **pp = &names_all; *pp; pp = &(*pp)->next)
            if (*pp == x) {
                *pp = x->next;
                break;
            }
        for (size_t i = 0; i < x->n; i++) free(x->e[i].fold), free(x->e[i].orig);
        for (size_t i = 0; i < x->nctr; i++) free(x->ctr[i].fold);
        free(x->e);
        free(x->ctr);
        pthread_mutex_destroy(&x->mu);
        free(x);
    }
    pthread_mutex_unlock(&names_mu);
}

static int names_exists(xnames *x, const char *name)
{
    char *f = dv_fold(name);
    pthread_mutex_lock(&x->mu);
    int r = f && names_find(x, f) != NULL;
    pthread_mutex_unlock(&x->mu);
    free(f);
    return r;
}

/* The commit point (exportNames.publish): an atomic no-replace link, retried with -2, -3, …
 * on a late collision. 1 published (out = the name), 0 skipped (dest_exists), -1 error. */
static int names_publish(xnames *x, int dirfd, const char *tmp, const char *base, const xopts *o, char *out,
                         size_t cap)
{
    size_t el = strlen(o->ext), bl = strlen(base);
    char   stem[MAX_FILENAME + 1];
    snprintf(stem, sizeof stem, "%.*s", (int)(bl >= el ? bl - el : bl), base);
    char *first = dv_fold(base);
    if (!first) return -1;
    int rc = -1;
    pthread_mutex_lock(&x->mu);
    for (long long i = 1;;) {
        char name[PATH_MAX];
        if (i > 1) snprintf(name, sizeof name, "%s-%lld%s", stem, i, o->ext);
        else snprintf(name, sizeof name, "%s", base);
        if (strlen(name) > MAX_FILENAME) {
            errno = ENAMETOOLONG;
            break;
        }
        char *key = dv_fold(name);
        if (!key) break;
        nentry *e = names_find(x, key);
        if (e && i == 1 && !strcmp(o->on_conflict, "replace") && e->orig[0]) {
            if (renameat(dirfd, tmp, dirfd, e->orig) != 0) {
                free(key);
                break;
            }
            snprintf(out, cap, "%s", e->orig);
            names_put(x, key, "");
            rc = 1;
            break;
        }
        if (!e) {
            if (linkat(dirfd, tmp, dirfd, name, 0) == 0) {
                snprintf(out, cap, "%s", name);
                names_put(x, key, "");
                rc = 1;
                break;
            }
            if (errno != EEXIST) {
                free(key);
                break;
            }
            int se = errno;
            names_put(x, key, "");
            errno = se;
        } else {
            free(key);
        }
        if (!strcmp(o->on_conflict, "skip")) {
            rc = 0;
            break;
        }
        long long next = i + 1;
        size_t    k;
        for (k = 0; k < x->nctr; k++)
            if (!strcmp(x->ctr[k].fold, first)) break;
        if (k < x->nctr && x->ctr[k].next > next) next = x->ctr[k].next;
        if (k == x->nctr) {
            void *nc = realloc(x->ctr, (x->nctr + 1) * sizeof *x->ctr);
            char *fd = strdup(first);
            if (!nc || !fd) {
                free(fd);
                if (nc) x->ctr = nc;
                break;
            }
            x->ctr          = nc;
            x->ctr[k].fold  = fd;
            x->nctr++;
        }
        x->ctr[k].next = next;
        i              = next;
    }
    pthread_mutex_unlock(&x->mu);
    free(first);
    return rc;
}

/* ---- the export job (export_batch.go) --------------------------------------------------- */

typedef struct xjob {
    app       *a;
    xopts      o;
    long long *ids;
    size_t     n;
    int        dirfd;
} xjob;

static void xjob_destroy(void *arg)
{
    xjob *j = arg;
    if (!j) return;
    if (j->dirfd >= 0) close(j->dirfd);
    if (j->o.has_naming) naming_free(&j->o.nm);
    free(j->ids);
    free(j);
}

typedef struct wctx {
    int         fd;
    int         err; /* errno of a failed write                                              */
    ok_job     *job;
    okp_cancel *cancel;
} wctx;

static int write_fd(void *user, const uint8_t *data, size_t len)
{
    wctx *w = user;
    if (w->job && ok_job_cancelled(w->job)) {
        okp_cancel_request(w->cancel);
        return 1;
    }
    while (len) {
        ssize_t n = write(w->fd, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            w->err = n < 0 ? errno : EIO;
            return 1;
        }
        data += n;
        len -= (size_t)n;
    }
    return 0;
}

static int job_cancelled(void *arg)
{
    return ok_job_cancelled((ok_job *)arg);
}

typedef struct xstats {
    uint32_t gpu_tiles;
    int      copied;
} xstats;

/* Renders one asset into fd (export.go renderExport). 0, or the failure code and message. */
static int render_export(ok_job *job, dv_src *src, const char *params, const xopts *o, int fd, xstats *stats,
                         char code[32], char msg[256])
{
    const char *doc = params ? params : dv_src_defaults(src);
    okp_err     e   = {0};
    okp_params *p   = dv_params_parse(doc, strlen(doc), &e);
    if (!p) {
        snprintf(code, 32, "%s", e.status == OKP_E_PARAMS ? "bad_params" : "internal_error");
        snprintf(msg, 256, "%s", e.msg);
        return -1;
    }
    if (!strcmp(o->sharpen, "print")) {
        float a = p->sharpen_amount * 1.5f, r = p->sharpen_radius * 1.5f;
        p->sharpen_amount = a < 0 ? 0 : a > 150 ? 150 : a;
        p->sharpen_radius = r < 0.5f ? 0.5f : r > 3 ? 3 : r;
    }
    okp_cancel *cancel = okp_cancel_new();
    wctx        w      = {fd, 0, job, cancel};
    okp_export_opts eo = {0};
    eo.format           = (uint32_t)o->format;
    eo.max_width = eo.max_height = (uint32_t)o->long_edge;
    eo.jpeg_quality     = (int32_t)o->quality;
    eo.jpeg_subsampling = !strcmp(o->subsampling, "444") ? OKP_SS_444 : OKP_SS_420;
    eo.colorspace       = OKP_CS_SRGB;
    eo.flags            = (o->gpu ? 0 : OKP_EXPORT_NO_GPU) | (!strcmp(o->metadata, "none") ? OKP_EXPORT_NO_EXIF : 0) |
               (!strcmp(o->metadata, "no_gps") ? OKP_EXPORT_NO_GPS : 0) |
               (!strcmp(o->sharpen, "none") ? OKP_EXPORT_NO_SHARPEN : 0);
    eo.cancel = cancel;
    int st    = OKP_E_NOMEM;
    if (cancel && dv_slot_acquire(job_cancelled, job) == 0) {
        const okp_image_info *in = dv_src_info(src);
        /* Only an absent edit means untouched; never bypass privacy, resize, crop or
         * orientation requests (camera JPEG passthrough, API.md 6.6). */
        if (!params && okp_params_lens_flags(p) == OKP_BASE_CAMERA_JPEG && !o->reencode &&
            o->format == OKP_EXPORT_JPEG && o->long_edge == 0 && !strcmp(o->metadata, "all") &&
            strcmp(o->sharpen, "print") != 0 && in->orientation == 1 && p->crop_x == 0 && p->crop_y == 0 &&
            p->crop_w == 1 && p->crop_h == 1 && p->crop_angle == 0 && p->rotate == 0 && !p->flip_h) {
            const uint8_t *jpg;
            size_t         len;
            st = okp_embedded_preview(dv_src_img(src), &jpg, &len, &e);
            if (st == OKP_OK) {
                st             = write_fd(&w, jpg, len) ? OKP_E_IO : OKP_OK;
                stats->copied = st == OKP_OK;
            }
        } else {
            st = okp_export_report(dv_src_img(src), p, &eo, write_fd, &w, &stats->gpu_tiles, &e);
        }
        dv_slot_release();
    } else if (cancel) {
        st = OKP_E_CANCELLED;
    }
    okp_cancel_free(cancel);
    free(p);
    if (st == OKP_OK) return 0;
    const char *m = e.msg[0] ? e.msg : okp_status_name(st);
    if (st == OKP_E_CANCELLED || ok_job_cancelled(job)) snprintf(code, 32, "cancelled"), snprintf(msg, 256, "cancelled");
    else if (w.err == ENOSPC) snprintf(code, 32, "no_space"), snprintf(msg, 256, "no space left on the destination");
    else if (st == OKP_E_IO) snprintf(code, 32, "io_error"), snprintf(msg, 256, "%s", w.err ? strerror(w.err) : m);
    else if (st == OKP_E_NOT_IMPLEMENTED) snprintf(code, 32, "not_implemented"), snprintf(msg, 256, "%s", m);
    else if (st == OKP_E_NOMEM || st == OKP_E_LIMIT) snprintf(code, 32, "unavailable"), snprintf(msg, 256, "%s", m);
    else if (st == OKP_E_PARAMS) snprintf(code, 32, "bad_params"), snprintf(msg, 256, "%s", m);
    else snprintf(code, 32, "decode_failed"), snprintf(msg, 256, "%s", m);
    return -1;
}

/* A fresh hidden temporary file in the destination (os.CreateTemp ".okp-export-*.part"). */
static int temp_in(int dirfd, char name[64])
{
    for (int tries = 0; tries < 100; tries++) {
        unsigned char b[6];
        if (app_random_bytes(b, sizeof b) != 0) return -1;
        snprintf(name, 64, ".okp-export-%02x%02x%02x%02x%02x%02x.part", b[0], b[1], b[2], b[3], b[4], b[5]);
        int fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0666);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}

/* The job result of API.md 6.6 (export.go exportResult, in its member order), also on a cancel
 * or a failure (Go returns res with the error). 0, or -1 (out of memory). */
static int export_result(ok_job *job, const xjob *j, double start, long long gpu, long long copied, long long exported,
                         const ds *skipped, const ds *failed, const ds *files)
{
    ds out = {0};
    ds_printf(&out, "{\"elapsed_ms\":%lld,\"gpu_requested\":%s,\"gpu_accelerated\":%lld,\"copied\":%lld,\"dest\":",
              (long long)((dv_mono() - start) * 1000), j->o.format == OKP_EXPORT_JPEG && j->o.gpu ? "true" : "false",
              gpu, copied);
    ds_jstrz(&out, j->o.dest);
    ds_printf(&out, ",\"exported\":%lld,\"skipped\":[", exported);
    if (skipped->n) ds_putn(&out, skipped->p, skipped->n);
    ds_puts(&out, "],\"failed\":[");
    if (failed->n) ds_putn(&out, failed->p, failed->n);
    ds_puts(&out, "],\"files\":[");
    if (files->n) ds_putn(&out, files->p, files->n);
    ds_puts(&out, "]}");
    int rc = ds_cstr(&out) ? wire_job_result(job, out.p) : -1;
    ds_free(&out);
    return rc;
}

static int export_job(ok_job *job, void *arg)
{
    xjob   *j     = arg;
    app    *a     = j->a;
    double  start = dv_mono();
    long long exported = 0, gpu = 0, copied = 0, nfailed = 0, nskipped = 0, nfiles = 0;
    ds      skipped = {0}, failed = {0}, files = {0};
    char    last[PATH_MAX] = ""; /* the current asset's name: Go's progress message */
    wire_job_unit(job, "assets");
    wire_job_log(job, "info", "export of %zu assets to %s", j->n, j->o.dest);
    xnames *names   = names_open(j->dirfd);
    if (!names) {
        int e = errno ? errno : ENOMEM;
        export_result(job, j, start, 0, 0, 0, &skipped, &failed, &files);
        wire_job_fail(job, "internal_error", "cannot read the destination folder %s: %s", j->o.dest, strerror(e));
        ok_job_progress(job, 0, (unsigned)j->n, "");
        return -1;
    }
    long long seq = j->o.has_naming ? j->o.nm.seq_start : 1;
    size_t    i;
    for (i = 0; i < j->n; i++) {
        if (ok_job_cancelled(job)) break;
        long long id = j->ids[i];
        dv_asset  x;
        char      code[32] = "", msg[256] = "", name[PATH_MAX] = "", skip[24] = "";
        int       r;
        pthread_mutex_lock(&a->mu);
        r = a->db ? dv_db_asset_locked(a, id, &x) : -1;
        pthread_mutex_unlock(&a->mu);
        snprintf(last, sizeof last, "%s", r == 0 ? x.name : "");
        ok_job_progress(job, (unsigned)i, (unsigned)j->n, last);
        if (r == 1) snprintf(code, sizeof code, "asset_not_found"), snprintf(msg, sizeof msg, "the asset no longer exists");
        else if (r < 0) snprintf(code, sizeof code, "internal_error"), snprintf(msg, sizeof msg, "cannot read the catalog");
        else if (x.reason[0]) snprintf(skip, sizeof skip, "unsupported_file");
        else {
            const char *why = NULL;
            if (j->o.has_naming) {
                if (naming_render(&j->o.nm, x.name, x.captured_at, x.imported_at, seq, j->o.ext, name, sizeof name, &why) == 0)
                    seq++;
            } else {
                const char *dot = strrchr(x.name, '.');
                size_t      sl  = dot ? (size_t)(dot - x.name) : strlen(x.name);
                if (snprintf(name, sizeof name, "%.*s%s", (int)sl, x.name, j->o.ext) >= (int)sizeof name)
                    why = "exported filename exceeds 255 bytes";
                else why = bad_filename(name);
            }
            if (why) snprintf(code, sizeof code, "bad_params"), snprintf(msg, sizeof msg, "%s", why), name[0] = '\0';
        }
        if (!code[0] && !skip[0] && !strcmp(j->o.on_conflict, "skip") && names_exists(names, name))
            snprintf(skip, sizeof skip, "dest_exists");
        char   published[PATH_MAX] = "";
        xstats stats               = {0};
        if (!code[0] && !skip[0]) {
            dv_src *src = dv_src_get(a, &x);
            dv_fail f;
            if (!src) snprintf(code, sizeof code, "unavailable"), snprintf(msg, sizeof msg, "out of memory");
            else if (dv_src_wait(src, &f) < 0) snprintf(code, sizeof code, "%s", f.code), snprintf(msg, sizeof msg, "%s", f.msg);
            else {
                char tmp[64];
                int  fd = temp_in(j->dirfd, tmp);
                /* Go layout: the user's file, 0666 &^ the start umask (ExportFileMode) */
                if (fd >= 0 && a->layout == APP_LAYOUT_GO && fchmod(fd, 0666 & ~start_umask) != 0) {
                    int e = errno;
                    close(fd);
                    unlinkat(j->dirfd, tmp, 0);
                    fd    = -1;
                    errno = e;
                }
                if (fd < 0) {
                    snprintf(code, sizeof code, "%s", errno == ENOSPC ? "no_space" : "io_error");
                    snprintf(msg, sizeof msg, "cannot create a file in the destination: %s", strerror(errno));
                } else {
                    int rr = render_export(job, src, x.edit_json, &j->o, fd, &stats, code, msg);
                    if (close(fd) != 0 && rr == 0) {
                        snprintf(code, sizeof code, "io_error");
                        snprintf(msg, sizeof msg, "%s", strerror(errno));
                        rr = -1;
                    }
                    if (rr == 0) {
                        int pr = names_publish(names, j->dirfd, tmp, name, &j->o, published, sizeof published);
                        if (pr == 0) snprintf(skip, sizeof skip, "dest_exists");
                        else if (pr < 0) {
                            int pe = errno;
                            snprintf(code, sizeof code, "%s", pe == ENOSPC ? "no_space" : "io_error");
                            snprintf(msg, sizeof msg, "cannot publish %.140s: %.80s", name, strerror(pe));
                        }
                    }
                    unlinkat(j->dirfd, tmp, 0);
                }
            }
            dv_src_release(src);
        }
        if (r == 0) dv_asset_free(&x);
        if (!strcmp(code, "cancelled") && !published[0]) break;
        if (code[0]) {
            wire_job_log(job, "error", "%s (asset %lld): %s", last, id, msg);
            ds_printf(&failed, "%s{\"id\":%lld,\"error\":", nfailed++ ? "," : "", id);
            ds_jstrz(&failed, code);
            ds_puts(&failed, ",\"message\":");
            ds_jstrz(&failed, msg);
            ds_putc(&failed, '}');
        } else if (skip[0]) {
            ds_printf(&skipped, "%s{\"id\":%lld,\"reason\":\"%s\"}", nskipped++ ? "," : "", id, skip);
        } else {
            exported++;
            if (stats.gpu_tiles) gpu++;
            if (stats.copied) copied++;
            if (nfiles < MAX_FILES) {
                if (nfiles++) ds_putc(&files, ',');
                ds_jstrz(&files, published);
            }
        }
        ok_job_progress(job, (unsigned)(i + 1), (unsigned)j->n, last);
    }
    names_close(names);
    int rc = ok_job_cancelled(job) ? -1 : 0; /* a cancel (or a stop) keeps the partial result */
    if (rc == 0) wire_job_log(job, "info", "exported %lld, skipped %lld, failed %lld", exported, nskipped, nfailed);
    /* The job result of API.md 6.6 (wire_job_result: no size limit), then the last progress. */
    if (export_result(job, j, start, gpu, copied, exported, &skipped, &failed, &files) != 0 && rc == 0) {
        wire_job_fail(job, "internal_error", "cannot encode the job result");
        rc = -1;
    }
    ok_job_progress(job, (unsigned)i, (unsigned)j->n, last);
    ds_free(&skipped);
    ds_free(&failed);
    ds_free(&files);
    return rc;
}

int dv_export_start(app *a, const ok_request *req, ok_response *res, const dj *body)
{
    static const char *const allowed[] = {"ids",        "filter",   "dest",     "format",      "quality",
                                          "subsampling", "long_edge", "colorspace", "sharpen",   "metadata",
                                          "on_conflict", "gpu",       "reencode",   "naming",    NULL};
    (void)req;
    const dj *ids = NULL, *filter = NULL, *dest = NULL, *nobj = NULL;
    xjob     *j   = calloc(1, sizeof *j);
    int       rc  = 0;
    if (!j) return dv_internal(res);
    j->a     = a;
    j->dirfd = -1;
    if (dv_f_known(res, body, "", allowed) < 0 || dv_f_arr(res, body, "", "ids", &ids) < 0 ||
        dv_f_str(res, body, "", "filter", &filter) < 0 || dv_f_str(res, body, "", "dest", &dest) < 0 ||
        dv_f_obj(res, body, "", "naming", &nobj) < 0)
        goto fail;
    for (size_t i = 0; ids && i < ids->n; i++)
        if (ids->items[i]->t != DJ_NUM || !ids->items[i]->is_int) {
            dv_bad(res, "ids", "ids has the wrong type");
            goto fail;
        }
    if (!ids == !filter) {
        dv_bad(res, "ids", "give exactly one of ids and filter");
        goto fail;
    }
    if (ids && (ids->n < 1 || ids->n > MAX_EXPORT_IDS)) {
        dv_bad(res, "ids", "ids must list 1 to 50000 asset ids");
        goto fail;
    }
    if (parse_dest(a, res, dest ? dest->s : NULL, &j->o) < 0 || parse_opts(res, body, &j->o) < 0) goto fail;
    if (nobj) {
        if (naming_parse(res, nobj, j->o.ext, &j->o.nm) < 0) goto fail;
        j->o.has_naming = 1;
    }
    /* A filter scope (export.go): ParseFilterString (400 bad_filter with its param), then
     * Catalog.AssetIDs under the catalog lock, in the filter's sort order, at most 1,000,000 ids
     * (MaxIDs); none is fine (the job exports nothing). The same parser and SQL as
     * GET /api/assets/ids (lib_filter.c). */
    lib_arena ar  = {0};
    lib_err   fe  = {0};
    lib_filter lf;
    if (filter) {
        if (filter_parse_string(&ar, filter->s, &lf, &fe) != 0) {
            if (!fe.status) err_set(&fe, 400, "bad_filter", "%s", ar.oom ? "out of memory" : "bad filter");
            if (ar.oom) err_set(&fe, 500, "internal_error", "internal error; see the daemon log");
            goto filter_fail;
        }
        int nolib = 0;
        pthread_mutex_lock(&a->mu);
        if (!a->db) nolib = 1;
        else if (lib_filter_ids(a->db, &ar, &lf, 1000000, &j->ids, &j->n, &fe) != 0 && !fe.status)
            err_set(&fe, 500, "internal_error", "internal error; see the daemon log");
        pthread_mutex_unlock(&a->mu);
        if (nolib) {
            app_error(res, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
            ar_free(&ar);
            goto fail;
        }
        if (fe.status) goto filter_fail;
        ar_free(&ar);
        goto scoped;
    filter_fail: {
        jbuf eb = {0};
        err_json(&fe, &eb);
        if (eb.err) dv_internal(res);
        else app_json(res, fe.status, jb_cstr(&eb));
        jb_free(&eb);
        err_free(&fe);
        ar_free(&ar);
        goto fail;
    }
    }
    /* Distinct ids in request order; every one must exist. */
    j->ids = malloc(ids->n * sizeof *j->ids);
    if (!j->ids) {
        dv_internal(res);
        goto fail;
    }
    for (size_t i = 0; i < ids->n; i++) {
        long long id  = ids->items[i]->i;
        int       dup = 0;
        for (size_t k = 0; k < j->n && !dup; k++) dup = j->ids[k] == id;
        if (!dup) j->ids[j->n++] = id;
    }
    long long *missing = malloc(j->n * sizeof *missing);
    size_t     nm      = 0;
    int        dberr   = 0;
    if (!missing) {
        dv_internal(res);
        goto fail;
    }
    pthread_mutex_lock(&a->mu);
    if (!a->db) dberr = 2;
    else {
        sqlite3_stmt *st;
        if (sqlite3_prepare_v2(a->db, "SELECT 1 FROM assets WHERE id = ?", -1, &st, NULL) != SQLITE_OK) dberr = 1;
        else {
            for (size_t i = 0; i < j->n && !dberr; i++) {
                sqlite3_bind_int64(st, 1, j->ids[i]);
                int s = sqlite3_step(st);
                if (s == SQLITE_DONE) missing[nm++] = j->ids[i];
                else if (s != SQLITE_ROW) dberr = 1;
                sqlite3_reset(st);
            }
            sqlite3_finalize(st);
        }
    }
    pthread_mutex_unlock(&a->mu);
    if (dberr || nm) {
        if (dberr == 2) app_error(res, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
        else if (dberr) dv_internal(res);
        else dv_not_found_ids(res, missing, nm);
        free(missing);
        goto fail;
    }
    free(missing);
scoped:
    if ((j->dirfd = open_dest(a, res, &j->o)) < 0) goto fail;
    if (!a->jobs) {
        dv_error(res, 503, "unavailable", "export jobs are not available", NULL);
        goto fail;
    }
    long long jid = app_jobs_submit(a->jobs, "export", export_job, j, xjob_destroy);
    if (jid <= 0) {
        dv_error(res, 503, "unavailable", "the export job could not be started", NULL);
        goto fail;
    }
    char out[64];
    snprintf(out, sizeof out, "{\"job_id\":\"j_%05lld\"}", jid);
    return app_json(res, 202, out);
fail:
    xjob_destroy(j);
    return rc;
}

/* ---- export presets (export_presets.go) ------------------------------------------------- */

/* The store is the settings row "export.presets": {"next_id": N, "presets": [...]}. Loaded
 * with app.mu held: *doc and *raw must be freed; *next is at least every id + 1. */
static int store_load_locked(app *a, char **raw, dj **doc, long long *next)
{
    *raw  = NULL;
    *doc  = NULL;
    *next = 1;
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(a->db, "SELECT value FROM settings WHERE key = ?", -1, &st, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(st, 1, SETTING_PRESETS, -1, SQLITE_STATIC);
    int s = sqlite3_step(st);
    if (s == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        *raw          = strdup(v ? v : "");
    }
    sqlite3_finalize(st);
    if (s != SQLITE_ROW && s != SQLITE_DONE) return -1;
    if (s == SQLITE_ROW && !*raw) return -1;
    if (!*raw || !**raw) return 0;
    *doc = dj_parse(*raw, strlen(*raw), NULL);
    if (!*doc || (*doc)->t != DJ_OBJ) return -1;
    const dj *n = dj_get(*doc, "next_id"), *ps = dj_get(*doc, "presets");
    if (n && n->t == DJ_NUM && n->is_int && n->i > 1) *next = n->i;
    if (ps && ps->t != DJ_ARR && ps->t != DJ_NULL) return -1;
    for (size_t i = 0; ps && ps->t == DJ_ARR && i < ps->n; i++) {
        const dj *id = dj_get(ps->items[i], "id");
        if (id && id->t == DJ_NUM && id->is_int && id->i >= *next) *next = id->i + 1;
    }
    return 0;
}

static const dj *store_presets(const dj *doc)
{
    const dj *ps = dj_get(doc, "presets");
    return ps && ps->t == DJ_ARR ? ps : NULL;
}

static long long preset_id(const dj *p)
{
    const dj *id = dj_get(p, "id");
    return id && id->t == DJ_NUM && id->is_int ? id->i : 0;
}

static const char *preset_name(const dj *p)
{
    const dj *n = dj_get(p, "name");
    return n && n->t == DJ_STR ? n->s : "";
}

static int store_save_locked(app *a, const char *json)
{
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(a->db,
                           "INSERT INTO settings(key, value) VALUES(?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
                           -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, SETTING_PRESETS, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, json, -1, SQLITE_STATIC);
    int s = sqlite3_step(st);
    sqlite3_finalize(st);
    return s == SQLITE_DONE ? 0 : -1;
}

typedef struct sorted_preset {
    const dj *p;
    char     *fold;
    long long id;
} sorted_preset;

static int cmp_preset(const void *x, const void *y)
{
    const sorted_preset *a = x, *b = y;
    int                  c = strcmp(a->fold ? a->fold : "", b->fold ? b->fold : "");
    if (c) return c;
    return a->id < b->id ? -1 : a->id > b->id;
}

int dv_export_presets_list(app *a, const ok_request *req, ok_response *res)
{
    const char *q = ok_req_query(req);
    if (q && *q) {
        char key[64];
        snprintf(key, sizeof key, "%.*s", (int)strcspn(q, "=&"), q);
        return dv_bad(res, key, "unknown query parameter \"%s\"", key);
    }
    char     *raw;
    dj       *doc;
    long long next;
    pthread_mutex_lock(&a->mu);
    int r = a->db ? store_load_locked(a, &raw, &doc, &next) : 2;
    pthread_mutex_unlock(&a->mu);
    if (r == 2) return app_error(res, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
    if (r < 0) {
        dj_free(doc);
        free(raw);
        return dv_internal(res);
    }
    const dj      *ps = store_presets(doc);
    size_t         n  = ps ? ps->n : 0;
    sorted_preset *sp = calloc(n ? n : 1, sizeof *sp);
    ds             d  = {0};
    if (!sp) d.oom = 1;
    for (size_t i = 0; sp && i < n; i++) {
        sp[i].p    = ps->items[i];
        sp[i].fold = dv_fold(preset_name(ps->items[i]));
        sp[i].id   = preset_id(ps->items[i]);
    }
    if (sp) qsort(sp, n, sizeof *sp, cmp_preset);
    ds_puts(&d, "{\"presets\":[");
    for (size_t i = 0; sp && i < n; i++) {
        if (i) ds_putc(&d, ',');
        ds_putn(&d, sp[i].p->raw, sp[i].p->rawlen);
        free(sp[i].fold);
    }
    ds_puts(&d, "]}");
    free(sp);
    dj_free(doc);
    free(raw);
    return dv_send(req, res, 200, &d);
}

int dv_export_presets_save(app *a, const ok_request *req, ok_response *res, const dj *body)
{
    static const char *const allowed[] = {"id",        "name",       "ask_dest", "dest",     "format",
                                          "gpu",       "reencode",   "quality",  "subsampling", "long_edge",
                                          "colorspace", "sharpen",   "metadata", "on_conflict", "naming",
                                          NULL};
    const dj *name = NULL, *dest = NULL, *nobj = NULL;
    long long id   = 0;
    int       has_id, ask = 0, rc = 0;
    xopts    *o    = calloc(1, sizeof *o);
    naming    nm;
    int       have_nm = 0;
    char      nbuf[512];
    if (!o) return dv_internal(res);
    if (dv_f_known(res, body, "", allowed) < 0 || (has_id = dv_f_int(res, body, "", "id", &id)) < 0 ||
        dv_f_str(res, body, "", "name", &name) < 0 || dv_f_bool(res, body, "", "ask_dest", &ask) < 0 ||
        dv_f_str(res, body, "", "dest", &dest) < 0 || dv_f_obj(res, body, "", "naming", &nobj) < 0)
        goto out;
    if (!name) {
        dv_bad(res, "name", "name must be 1 to 100 characters");
        goto out;
    }
    snprintf(nbuf, sizeof nbuf, "%s", name->s);
    trim_space(nbuf);
    long runes = dj_utf8_count(nbuf, strlen(nbuf));
    if (!*nbuf || runes < 1 || runes > 100 || strlen(name->s) != name->slen || name->slen >= sizeof nbuf ||
        dv_has_control(nbuf)) {
        dv_bad(res, "name", "name must be 1 to 100 characters without control characters");
        goto out;
    }
    if (!ask) {
        char dbuf[PATH_MAX];
        if (!dest || dest->slen >= sizeof dbuf) {
            dv_bad(res, "dest", "dest is required unless ask_dest is true");
            goto out;
        }
        snprintf(dbuf, sizeof dbuf, "%s", dest->s);
        trim_space(dbuf);
        if (!*dbuf) {
            dv_bad(res, "dest", "dest is required unless ask_dest is true");
            goto out;
        }
        if (!dj_utf8_valid(dbuf, strlen(dbuf)) || parse_dest(a, res, dbuf, o) < 0) goto out;
    }
    if (parse_opts(res, body, o) < 0) goto out;
    if (naming_parse(res, nobj, o->ext, &nm) < 0) goto out;
    have_nm = 1;
    char *fold = dv_fold(nbuf);
    char  now[32];
    dv_now(now);
    ds    pj = {0};
    ds_puts(&pj, "\"name\":");
    ds_jstrz(&pj, nbuf);
    ds_printf(&pj, ",\"ask_dest\":%s,\"dest\":", ask ? "true" : "false");
    ds_jstrz(&pj, ask ? "" : o->dest);
    ds_puts(&pj, ",\"format\":");
    ds_jstrz(&pj, o->fmt);
    ds_printf(&pj, ",\"gpu\":%s,\"reencode\":%s,\"quality\":%lld,\"subsampling\":\"%s\",\"long_edge\":%lld,"
                   "\"colorspace\":\"%s\",\"sharpen\":\"%s\",\"metadata\":\"%s\",\"on_conflict\":\"%s\",\"naming\":",
              o->gpu ? "true" : "false", o->reencode ? "true" : "false", o->quality, o->subsampling, o->long_edge,
              o->colorspace, o->sharpen, o->metadata, o->on_conflict);
    naming_json(&pj, &nm);
    int r = 0; /* 0 ok, 1 not found, 2 conflict, 3 internal, 4 no library */
    ds  store = {0}, one = {0};
    pthread_mutex_lock(&a->mu);
    char     *raw = NULL;
    dj       *doc = NULL;
    long long next;
    if (!fold || !ds_cstr(&pj)) r = 3;
    else if (!a->db) r = 4;
    else if (dv_db_begin(a) != 0) r = 3;
    else {
        if (store_load_locked(a, &raw, &doc, &next) < 0) r = 3;
        const dj *ps     = store_presets(doc);
        long long target = -1;
        for (size_t i = 0; !r && has_id && ps && i < ps->n; i++)
            if (preset_id(ps->items[i]) == id) target = (long long)i;
        if (!r && has_id && target < 0) r = 1;
        for (size_t i = 0; !r && ps && i < ps->n; i++) {
            if ((long long)i == target) continue;
            char *f = dv_fold(preset_name(ps->items[i]));
            if (f && !strcmp(f, fold)) r = 2;
            free(f);
        }
        if (!r) {
            const char *created = now;
            long long   pid     = next;
            if (target >= 0) {
                const dj *c = dj_get(ps->items[target], "created_at");
                if (c && c->t == DJ_STR) created = c->s;
                pid = id;
            }
            ds_printf(&one, "{\"id\":%lld,", pid);
            ds_puts(&one, pj.p);
            ds_puts(&one, ",\"created_at\":");
            ds_jstrz(&one, created);
            ds_puts(&one, ",\"updated_at\":");
            ds_jstrz(&one, now);
            ds_putc(&one, '}');
            ds_printf(&store, "{\"next_id\":%lld,\"presets\":[", target >= 0 ? next : next + 1);
            int first = 1;
            for (size_t i = 0; ps && i < ps->n; i++) {
                if (!first) ds_putc(&store, ',');
                first = 0;
                if ((long long)i == target) ds_puts(&store, one.p ? one.p : "");
                else ds_putn(&store, ps->items[i]->raw, ps->items[i]->rawlen);
            }
            if (target < 0) {
                if (!first) ds_putc(&store, ',');
                ds_puts(&store, one.p ? one.p : "");
            }
            ds_puts(&store, "]}");
            if (!ds_cstr(&store) || !ds_cstr(&one) || store_save_locked(a, store.p) < 0) r = 3;
        }
        if (r == 0) {
            if (dv_db_commit(a) != 0) r = 3;
        } else dv_db_rollback(a);
    }
    pthread_mutex_unlock(&a->mu);
    dj_free(doc);
    free(raw);
    free(fold);
    ds_free(&pj);
    if (r == 1) rc = app_error(res, 404, "preset_not_found", "no such preset");
    else if (r == 2) rc = app_error(res, 409, "conflict", "an export preset with this name exists");
    else if (r == 3) rc = dv_internal(res);
    else if (r == 4) rc = app_error(res, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
    else {
        ds d = {0};
        ds_puts(&d, "{\"preset\":");
        ds_puts(&d, one.p);
        ds_putc(&d, '}');
        rc = dv_send(req, res, 200, &d);
    }
    ds_free(&store);
    ds_free(&one);
out:
    if (have_nm) naming_free(&nm);
    free(o);
    return rc;
}

int dv_export_presets_delete(app *a, const ok_request *req, ok_response *res, long long id)
{
    (void)req;
    int r = 0;
    ds  store = {0};
    pthread_mutex_lock(&a->mu);
    char     *raw = NULL;
    dj       *doc = NULL;
    long long next;
    if (!a->db) r = 4;
    else if (dv_db_begin(a) != 0) r = 3;
    else {
        if (store_load_locked(a, &raw, &doc, &next) < 0) r = 3;
        const dj *ps     = store_presets(doc);
        long long target = -1;
        for (size_t i = 0; !r && ps && i < ps->n; i++)
            if (preset_id(ps->items[i]) == id) target = (long long)i;
        if (!r && target < 0) r = 1;
        if (!r) {
            ds_printf(&store, "{\"next_id\":%lld,\"presets\":[", next);
            int first = 1;
            for (size_t i = 0; i < ps->n; i++) {
                if ((long long)i == target) continue;
                if (!first) ds_putc(&store, ',');
                first = 0;
                ds_putn(&store, ps->items[i]->raw, ps->items[i]->rawlen);
            }
            ds_puts(&store, "]}");
            if (!ds_cstr(&store) || store_save_locked(a, store.p) < 0) r = 3;
        }
        if (r == 0) {
            if (dv_db_commit(a) != 0) r = 3;
        } else dv_db_rollback(a);
    }
    pthread_mutex_unlock(&a->mu);
    dj_free(doc);
    free(raw);
    ds_free(&store);
    if (r == 1) return app_error(res, 404, "preset_not_found", "no such preset");
    if (r == 3) return dv_internal(res);
    if (r == 4) return app_error(res, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
    return app_json(res, 200, "{\"deleted\":1}");
}
