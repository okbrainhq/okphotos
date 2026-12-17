/* import.c - HTTP handlers of the import endpoints (docs/API.md 7, internal/server/routes.go
 * lines 78-86) for the native daemon, plus POST /api/import/upload:
 *
 *   GET  /api/fs/list                        one directory below ROOT/inbox or ROOT/originals
 *   GET  /api/import/sources                 the inbox and recent import sources
 *   POST /api/import/scan                    202 {job_id, scan_id}, job kind import_scan
 *   GET  /api/import/scan/{scan_id}          the scan object
 *   GET  /api/import/scan/{scan_id}/items    its files, keyset paged
 *   GET  /img/scan/{scan_id}/{index}         a 384 px JPEG made by the C core
 *   POST /api/import                         202 {job_id, import_id}, job kind import
 *   POST /api/import/in-place                202 {job_id}, job kind import_in_place
 *   POST /api/import/upload?name=LEAF        a raw image body stored as ROOT/inbox/LEAF
 *
 * The daemon's guards (Host, Origin, Sec-Fetch-Site, X-OKPhotos) run before import_handle.
 * Jobs go through the wire registry (wire_jobs.h): refs as Go's importapi gives them, unit
 * files, the whole result (wire_job_result), Go's error codes and log lines. The final
 * ok_job_progress message still carries the result (or its counts) for hosts without it.
 *
 * Go layout (--state, native/EXISTING.md "Import"): okphotosd's contract instead. Sources are
 * any readable local directory (im_go.c), imports copy into STATE/inbox and hand off to the
 * store operation (im_gorun.c), add in place works on a local tier root of config.json, and
 * /api/import/upload (native only) does not exist: 404 as for any unknown path.
 */
#include "im.h"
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
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

im_state G = {.mu = PTHREAD_MUTEX_INITIALIZER};

/* app.h "Layouts": this module serves a Go layout (okphotosd's import contract, im_go*.c). */
const int import_go_layout = 1;

/* The import job of the layout. */
static int (*import_fn(void))(ok_job *, void *) { return G.go ? im_go_import_job : im_import_job; }

void im_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("okphotos import: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ---- replies ---------------------------------------------------------------------------------- */

static int reply(ok_response *res, int status, im_jb *b) {
    const char *s = im_jb_cstr(b);
    int rc = s ? app_json(res, status, s) : app_error(res, 500, "internal_error", "out of memory");
    im_jb_free(b);
    return rc < 0 ? -1 : 0;
}

/* An error with one extra string field (param, root) or none. */
static int fail(ok_response *res, int status, const char *code, const char *msg, const char *key, const char *val) {
    if (!key) return app_error(res, status, code, msg) < 0 ? -1 : 0;
    im_jb b = {0};
    im_jb_raw(&b, "{\"error\":");
    im_jb_str(&b, code);
    im_jb_raw(&b, ",\"message\":");
    im_jb_str(&b, msg);
    im_jb_raw(&b, ",\"");
    im_jb_raw(&b, key);
    im_jb_raw(&b, "\":");
    im_jb_str(&b, val);
    im_jb_raw(&b, "}");
    return reply(res, status, &b);
}

static int bad(ok_response *res, const char *param, const char *msg) {
    return fail(res, 400, "bad_request", msg, "param", param);
}

static int internal(ok_response *res) { return fail(res, 500, "internal_error", "internal error", NULL, NULL); }

static int fs_fail(ok_response *res, int e, const char *what) {
    char msg[160];
    switch (e) {
    case IM_E_NOTFOUND:
        snprintf(msg, sizeof msg, "%s does not exist", what);
        return fail(res, 404, "fs_not_found", msg, NULL, NULL);
    case IM_E_NOTDIR:
        snprintf(msg, sizeof msg, "%s is not a directory", what);
        return fail(res, 400, "fs_not_dir", msg, NULL, NULL);
    case IM_E_DENIED:
        snprintf(msg, sizeof msg, "%s cannot be read (symlinks are not followed)", what);
        return fail(res, 403, "fs_denied", msg, NULL, NULL);
    }
    snprintf(msg, sizeof msg, "%s cannot be read", what);
    return fail(res, 403, "fs_denied", msg, NULL, NULL);
}

/* 409 job_running with the unfinished job's id (Go: the manager's running job of kind; a slot
 * still being submitted (-1) asks the registry). */
static int job_running(ok_response *res, long long job, const char *what, const char *kind) {
    im_jb b = {0};
    char id[32] = "";
    if (job <= 0) job = wire_jobs_unfinished(kind);
    if (job > 0) snprintf(id, sizeof id, IM_JOB_ID_FMT, job);
    im_jb_fmt(&b, "{\"error\":\"job_running\",\"message\":\"%s job is already running\",\"job_id\":", what);
    if (job > 0) im_jb_str(&b, id);
    else im_jb_raw(&b, "null");
    im_jb_raw(&b, "}");
    return reply(res, 409, &b);
}

/* 503 root_offline for a tier root that is not usable (docs/API.md 1.7: extra "root"). */
static int root_offline(ok_response *res, const char *tier, int why) {
    char msg[200];
    snprintf(msg, sizeof msg, "the %s root is %s; set the storage roots (PUT /api/storage/roots) with its marker", tier,
             why == IM_TIER_UNSET ? "not set" : why == IM_TIER_INVALID ? "not a folder below ROOT/originals" : "offline");
    return fail(res, 503, "root_offline", msg, "root", tier);
}

/* ---- requests --------------------------------------------------------------------------------- */

/* Rejects query keys not in allowed (NULL-terminated): 400 bad_request naming the key. */
static int check_query(const ok_request *req, ok_response *res, const char *const *allowed, int *replied) {
    const char *q = ok_req_query(req);
    *replied = 0;
    while (q && *q) {
        const char *amp = strchr(q, '&');
        size_t len = amp ? (size_t)(amp - q) : strlen(q);
        const char *eq = memchr(q, '=', len);
        size_t kl = eq ? (size_t)(eq - q) : len;
        int ok = kl == 0 && len == 0;
        for (size_t i = 0; !ok && allowed && allowed[i]; i++)
            ok = strlen(allowed[i]) == kl && strncmp(allowed[i], q, kl) == 0;
        if (!ok) {
            char key[80];
            snprintf(key, sizeof key, "%.*s", (int)(kl < 64 ? kl : 64), q);
            if (!im_valid_utf8(key, strlen(key))) snprintf(key, sizeof key, "?");
            *replied = 1;
            char msg[128];
            snprintf(msg, sizeof msg, "unknown query parameter %s", key);
            return bad(res, key, msg);
        }
        q = amp ? amp + 1 : NULL;
    }
    return 0;
}

/* A query value: 0 found, 1 missing, -1 replied (invalid, duplicate or too long). */
static int query_value(const ok_request *req, ok_response *res, const char *key, char *out, size_t cap, int *rc) {
    int p = ok_req_param(req, key, out, cap, NULL);
    if (p == OK_PARAM_OK) return 0;
    if (p == OK_PARAM_MISSING) return 1;
    char msg[96];
    snprintf(msg, sizeof msg, "%s must be given once, as valid UTF-8 of a sane length", key);
    *rc = bad(res, key, msg);
    return -1;
}

/* Reads the JSON object body. Returns 0, or -1 after replying. */
static int read_body(const ok_request *req, ok_response *res, im_body *jb, int *rc) {
    memset(jb, 0, sizeof *jb);
    char ct[128];
    int h = ok_req_header(req, "Content-Type", ct, sizeof ct);
    int json = 0;
    if (h == OK_PARAM_OK) {
        size_t n = strcspn(ct, ";");
        while (n > 0 && (ct[n - 1] == ' ' || ct[n - 1] == '\t')) n--;
        json = n == 16 && strncasecmp(ct, "application/json", 16) == 0;
    }
    if (!json) {
        *rc = fail(res, 415, "unsupported_media_type", "the body must be sent as application/json", NULL, NULL);
        return -1;
    }
    if (ok_req_body_size(req) > IM_BODY_MAX) {
        *rc = fail(res, 413, "too_large", "the body is larger than 1 MiB", NULL, NULL);
        return -1;
    }
    char *text = NULL;
    if (app_body(req, &text, IM_BODY_MAX) != 0) {
        free(text);
        *rc = fail(res, 400, "invalid_json", "the body must be one JSON object", NULL, NULL);
        return -1;
    }
    if (im_body_open(jb, text) != 0) { /* jb owns text now */
        im_body_close(jb);
        *rc = fail(res, 400, "invalid_json", "the body must be one JSON object", NULL, NULL);
        return -1;
    }
    return 0;
}

static int unknown_fields(im_body *jb, ok_response *res, const char *const *allowed, int *rc) {
    char *k = im_body_unknown_key(jb, allowed);
    if (!k) return 0;
    char msg[128];
    snprintf(msg, sizeof msg, "unknown field %.64s", k);
    *rc = bad(res, k, msg);
    free(k);
    return -1;
}

/* ---- module state ------------------------------------------------------------------------------- */

static void drop_scan_locked(int i) {
    im_scan *s = G.scans[i];
    G.scans[i] = NULL;
    s->dropped = 1;
    if (--s->refs == 0) {
        im_items_free(s->items, s->n_total);
        free(s->source);
        free(s->dest);
        free(s->in_root_folder);
        free(s);
    }
}

static void sweep_locked(void) {
    int64_t now = (int64_t)time(NULL);
    for (int i = 0; i < IM_MAX_SCANS; i++)
        if (G.scans[i] && G.scans[i]->ended && now - G.scans[i]->ended > IM_SCAN_TTL_SEC) drop_scan_locked(i);
}

/* A live scan with a reference taken, or NULL. */
static im_scan *find_scan(const char *id, int *slot) {
    if (!im_valid_id(id)) return NULL;
    pthread_mutex_lock(&G.mu);
    sweep_locked();
    im_scan *s = NULL;
    for (int i = 0; i < IM_MAX_SCANS; i++) {
        if (G.scans[i] && strcmp(G.scans[i]->id, id) == 0) {
            s = G.scans[i];
            s->refs++;
            if (slot) *slot = i;
        }
    }
    pthread_mutex_unlock(&G.mu);
    return s;
}

static int no_scan(ok_response *res, const char *id) {
    char msg[128];
    snprintf(msg, sizeof msg, "unknown or expired scan %.64s", id);
    return fail(res, 404, "scan_not_found", msg, NULL, NULL);
}

static im_jobarg *jobarg(unsigned gen, const char *text) {
    size_t n = strlen(text) + 1;
    im_jobarg *a = malloc(sizeof *a + n);
    if (a) {
        a->gen = gen;
        a->resumed = 0;
        memcpy(a->text, text, n);
    }
    return a;
}

/* The refs of an import job (Go importapi): {"import_id"[,"scan_id"]}. malloc'd or NULL. */
static char *import_refs(const char *import_id, const char *scan_id) {
    im_jb b = {0};
    im_jb_raw(&b, "{\"import_id\":");
    im_jb_str(&b, import_id);
    if (scan_id) {
        im_jb_raw(&b, ",\"scan_id\":");
        im_jb_str(&b, scan_id);
    }
    im_jb_raw(&b, "}");
    const char *t = im_jb_cstr(&b);
    char *out = t ? im_strdup(t) : NULL;
    im_jb_free(&b);
    return out;
}

/* Starts an import job for id, an import an earlier daemon left running (G.mu not held).
 * Returns the job id or <= 0. */
static long long start_import(app *a, const char *id) {
    pthread_mutex_lock(&G.mu);
    if (G.import_job != 0) {
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    unsigned gen = ++G.import_gen;
    G.import_job = -1;
    pthread_mutex_unlock(&G.mu);
    im_jobarg *arg = jobarg(gen, id);
    char *refs = import_refs(id, NULL); /* session.go: a resumed import has only import_id */
    if (arg) arg->resumed = 1;
    long long jid = arg && refs ? app_jobs_submit_refs(a->jobs, "import", refs, import_fn(), arg, im_import_arg_free) : 0;
    if (jid <= 0) free(arg);
    free(refs);
    pthread_mutex_lock(&G.mu);
    if (G.import_gen == gen && G.import_job == -1) G.import_job = jid > 0 ? jid : 0;
    pthread_mutex_unlock(&G.mu);
    return jid;
}

void im_job_result(ok_job *job, unsigned done, unsigned total, const char *full, const char *counts) {
    /* The whole result first: the registry then never takes the message below for it. */
    if (full && wire_job_result(job, full) != 0) im_log("a job result could not be recorded (%s)", strerror(errno));
    if (full && strlen(full) <= 255) {
        ok_job_progress(job, done, total, full);
    } else {
        ok_job_progress(job, done, total, counts);
    }
    /* (Go layout: the import job publishes events.ImportData itself, im_gorun.c.) */
}

/* Releases the import slot of generation gen; with resume_next (from the job itself, never from
 * a destroy callback) starts the next import an earlier daemon left running. */
void im_job_done_import(unsigned gen, int resume_next) {
    char *next = NULL;
    pthread_mutex_lock(&G.mu);
    if (G.import_gen == gen) G.import_job = 0;
    if (resume_next && G.n_resume) {
        next = G.resume[--G.n_resume];
        if (!G.n_resume) { free(G.resume); G.resume = NULL; }
    }
    pthread_mutex_unlock(&G.mu);
    if (next) {
        if (start_import(G.a, next) <= 0) im_log("import %s could not be resumed; it resumes with the next start", next);
        free(next);
    }
}

void im_job_done_inplace(unsigned gen) {
    pthread_mutex_lock(&G.mu);
    if (G.inplace_gen == gen) G.inplace_job = 0;
    pthread_mutex_unlock(&G.mu);
}

/* First call (import_recover at start, else the first request): resolve ROOT, drop leftover
 * upload parts, queue the imports a stop interrupted (resumed one at a time). Idempotent; -1
 * when the root cannot be resolved or the catalog cannot be read (then it is tried again). */
int im_init(app *a) {
    pthread_mutex_lock(&G.mu);
    if (G.root) {
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    pthread_mutex_unlock(&G.mu);
    int go = a->layout == APP_LAYOUT_GO; /* no ROOT: STATE marks the module initialised */
    char *real = go ? im_strdup(a->state_dir) : realpath(a->root, NULL);
    if (!real) {
        im_log("cannot resolve the root %s: %s", go ? a->state_dir : a->root, strerror(errno));
        return -1;
    }
    /* Imports left running, oldest first: one job at a time (docs/API.md 1.8). */
    char **ids = NULL;
    size_t n = 0, cap = 0;
    int bad = 0;
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(a->db, "SELECT import_id FROM imports WHERE state = 'running' ORDER BY seq DESC", -1, &st, NULL) == SQLITE_OK) {
        int s;
        while ((s = sqlite3_step(st)) == SQLITE_ROW) {
            if (n == cap) {
                cap = cap ? cap * 2 : 4;
                char **nv = realloc(ids, cap * sizeof *nv);
                if (!nv) { bad = 1; break; }
                ids = nv;
            }
            char *id = im_strdup((const char *)sqlite3_column_text(st, 0));
            if (!id) { bad = 1; break; }
            ids[n++] = id;
        }
        if (s != SQLITE_DONE && s != SQLITE_ROW) bad = 1;
    } else {
        bad = 1;
    }
    if (bad) im_log("cannot read the imports to resume: %s", sqlite3_errmsg(a->db));
    sqlite3_finalize(st);
    pthread_mutex_unlock(&a->mu);
    if (bad) {
        im_strings_free(ids, n);
        free(real);
        return -1;
    }
    pthread_mutex_lock(&G.mu);
    if (G.root) { /* another thread got here first */
        pthread_mutex_unlock(&G.mu);
        im_strings_free(ids, n);
        free(real);
        return 0;
    }
    G.a = a;
    G.root = real;
    G.recovered = 1;
    G.go = go;
    pthread_mutex_unlock(&G.mu);

    int t = go ? -1 : im_open_in(G.root, "temp", "", 'd'); /* upload parts: native only */
    if (t >= 0) {
        int d = dup(t);
        DIR *dir = d >= 0 ? fdopendir(d) : NULL;
        struct dirent *e;
        while (dir && (e = readdir(dir)))
            if (strncmp(e->d_name, "upload-", 7) == 0) unlinkat(t, e->d_name, 0);
        if (dir) closedir(dir);
        else if (d >= 0) close(d);
        close(t);
    }
    if (n) {
        char *first = ids[--n];
        pthread_mutex_lock(&G.mu);
        G.resume = n ? ids : NULL;
        G.n_resume = n;
        pthread_mutex_unlock(&G.mu);
        if (!n) free(ids);
        im_log("resuming import %s after a restart", first);
        if (start_import(a, first) <= 0) im_log("import %s could not be resumed", first);
        free(first);
    } else {
        free(ids);
    }
    return 0;
}

int import_recover(app *a) { return im_init(a); }

/* app.h "Live catalog maintenance": another catalog was installed (storageapi dropScans). Every
 * scan is forgotten: its duplicate and name decisions were made against the old catalog. No scan
 * or import job runs then (the maintenance waited for every job). */
void import_catalog_replaced(app *a) {
    (void)a;
    pthread_mutex_lock(&G.mu);
    for (int i = 0; i < IM_MAX_SCANS; i++)
        if (G.scans[i]) drop_scan_locked(i);
    pthread_mutex_unlock(&G.mu);
}

/* ---- GET /api/fs/list ------------------------------------------------------------------------- */

typedef struct fsent {
    char *name;
    int dir, readable;
    int64_t size, mtime_ns;
} fsent;

static int fs_cmp(const void *pa, const void *pb) {
    const fsent *a = pa, *b = pb;
    if (a->dir != b->dir) return a->dir ? -1 : 1;
    int c = strcasecmp(a->name, b->name); /* ASCII case-insensitive in the C locale */
    return c ? c : strcmp(a->name, b->name);
}

/* {"role": ROLE, "folder": PATH} for a path inside a tier root, else null (docs/API.md 7). */
static void in_root_json(im_jb *b, const char *role, const char *folder) {
    if (!role) {
        im_jb_raw(b, "null");
        return;
    }
    im_jb_raw(b, "{\"role\":");
    im_jb_str(b, role);
    im_jb_raw(b, ",\"folder\":");
    im_jb_str(b, folder ? folder : "");
    im_jb_raw(b, "}");
}

/* Go layout: fslist.go getFSList, one directory of the machine (symlinks listed by what they
 * point to, as Go does; nothing is written). */
static int go_fs_error(ok_response *res, int e) {
    char msg[160];
    switch (e) {
    case ENOTDIR: return fail(res, 400, "fs_not_dir", "not a directory", NULL, NULL);
    case ENOENT: return fail(res, 404, "fs_not_found", "no such directory", NULL, NULL);
    case EACCES: case EPERM: return fail(res, 403, "fs_denied", "permission denied", NULL, NULL);
    }
    snprintf(msg, sizeof msg, "cannot read: %s", strerror(e));
    return fail(res, 403, "fs_denied", msg, NULL, NULL);
}

static int go_fs_list(app *a, const ok_request *req, ok_response *res) {
    static const char *const allowed[] = {"path", "files", NULL};
    int rc = 0, replied;
    if (check_query(req, res, allowed, &replied) || replied) return 0;
    char files_s[8], *path = malloc(PATH_MAX);
    if (!path) return internal(res);
    int files = 0;
    int k = query_value(req, res, "files", files_s, sizeof files_s, &rc);
    if (k < 0) { free(path); return rc; }
    if (k == 0 && strcmp(files_s, "1") == 0) files = 1;
    else if (k == 0 && *files_s && strcmp(files_s, "0") != 0) { free(path); return bad(res, "files", "files must be 1 or 0"); }
    k = query_value(req, res, "path", path, PATH_MAX, &rc);
    if (k < 0) { free(path); return rc; }
    if (k == 1) { /* os.UserHomeDir */
        const char *home = getenv("HOME");
        if (!home || !*home) { free(path); return internal(res); }
        snprintf(path, PATH_MAX, "%s", home);
    }
    if (!im_clean_abs(path)) { free(path); return bad(res, "path", "path must be an absolute, clean path"); }
    struct stat pst;
    if (stat(path, &pst) != 0) { int e = errno; free(path); return go_fs_error(res, e); }
    if (!S_ISDIR(pst.st_mode)) { free(path); return go_fs_error(res, ENOTDIR); }
    DIR *dir = opendir(path);
    if (!dir) { int e = errno; free(path); return go_fs_error(res, e); }
    fsent *v = NULL;
    size_t n = 0, cap = 0;
    struct dirent *e;
    int oom = 0;
    while (!oom && (e = readdir(dir))) {
        if (e->d_name[0] == '.') continue;
        struct stat st, lst;
        if (fstatat(dirfd(dir), e->d_name, &st, 0) != 0) { /* follows symlinks */
            if (fstatat(dirfd(dir), e->d_name, &lst, AT_SYMLINK_NOFOLLOW) != 0 || S_ISLNK(lst.st_mode)) continue; /* dangling */
            st = lst;
        }
        int isdir = S_ISDIR(st.st_mode);
        if (!isdir && (!files || !S_ISREG(st.st_mode))) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            fsent *nv = realloc(v, cap * sizeof *nv);
            if (!nv) { oom = 1; break; }
            v = nv;
        }
        v[n].name = im_strdup(e->d_name);
        if (!v[n].name) { oom = 1; break; }
        v[n].dir = isdir;
        v[n].size = st.st_size;
        v[n].mtime_ns = (int64_t)APP_STAT_MTIM(st).tv_sec * 1000000000;
        v[n].readable = faccessat(dirfd(dir), e->d_name, isdir ? R_OK | X_OK : R_OK, 0) == 0;
        n++;
    }
    closedir(dir);
    if (oom) {
        for (size_t i = 0; i < n; i++) free(v[i].name);
        free(v);
        free(path);
        return internal(res);
    }
    if (n) qsort(v, n, sizeof *v, fs_cmp);
    im_jb b = {0};
    im_jb_raw(&b, "{\"path\":");
    im_jb_str(&b, path);
    im_jb_raw(&b, ",\"parent\":");
    if (strcmp(path, "/") == 0) im_jb_raw(&b, "null");
    else {
        char *slash = strrchr(path, '/');
        if (slash == path) im_jb_raw(&b, "\"/\"");
        else im_jb_strn(&b, path, (size_t)(slash - path));
    }
    im_jb_raw(&b, ",\"in_root\":");
    char *folder = NULL;
    const char *role = im_go_in_root(a, path, &folder);
    in_root_json(&b, role, folder);
    free(folder);
    im_jb_raw(&b, ",\"entries\":[");
    size_t shown = n < IM_LIST_MAX ? n : IM_LIST_MAX;
    for (size_t i = 0; i < shown; i++) {
        im_jb_raw(&b, i ? ",{\"name\":" : "{\"name\":");
        im_jb_str(&b, v[i].name);
        im_jb_raw(&b, ",\"path\":");
        char *full = strcmp(path, "/") == 0 ? im_printf("/%s", v[i].name) : im_printf("%s/%s", path, v[i].name);
        im_jb_str(&b, full ? full : "");
        free(full);
        im_jb_fmt(&b, ",\"dir\":%s,\"size\":", v[i].dir ? "true" : "false");
        if (v[i].dir) im_jb_raw(&b, "null");
        else im_jb_fmt(&b, "%lld", (long long)v[i].size);
        im_jb_raw(&b, ",\"mtime\":");
        im_jb_time(&b, v[i].mtime_ns, 1);
        im_jb_fmt(&b, ",\"readable\":%s}", v[i].readable ? "true" : "false");
    }
    im_jb_fmt(&b, "],\"truncated\":%s}", n > IM_LIST_MAX ? "true" : "false");
    for (size_t i = 0; i < n; i++) free(v[i].name);
    free(v);
    free(path);
    return reply(res, 200, &b);
}

static int fs_list(app *a, const ok_request *req, ok_response *res) {
    static const char *const allowed[] = {"path", "files", NULL};
    int rc = 0, replied;
    if (G.go) return go_fs_list(a, req, res);
    if (check_query(req, res, allowed, &replied) || replied) return 0;
    char files_s[8], *path = malloc(PATH_MAX);
    if (!path) return internal(res);
    int files = 0;
    int k = query_value(req, res, "files", files_s, sizeof files_s, &rc);
    if (k < 0) { free(path); return rc; }
    if (k == 0) {
        if (strcmp(files_s, "1") == 0) files = 1;
        else if (strcmp(files_s, "0") != 0) { free(path); return bad(res, "files", "files must be 1 or 0"); }
    }
    k = query_value(req, res, "path", path, PATH_MAX, &rc);
    if (k < 0) { free(path); return rc; }
    if (k == 1) snprintf(path, PATH_MAX, "%s/inbox", G.root);
    if (!im_clean_abs(path)) { free(path); return bad(res, "path", "path must be an absolute, clean path"); }
    const char *rel;
    int area = im_area(G.root, path, &rel);
    if (area != IM_AREA_INBOX && area != IM_AREA_ORIGINALS) {
        free(path);
        return fail(res, 403, "fs_denied", "only the library's inbox and originals can be browsed", NULL, NULL);
    }
    int dfd = im_open_in(G.root, area == IM_AREA_INBOX ? "inbox" : "originals", rel, 'd');
    if (dfd < 0) { free(path); return fs_fail(res, -dfd, "path"); }
    DIR *dir = fdopendir(dfd);
    if (!dir) { close(dfd); free(path); return fs_fail(res, IM_E_IO, "path"); }
    fsent *v = NULL;
    size_t n = 0, cap = 0;
    struct dirent *e;
    int oom = 0;
    while (!oom && (e = readdir(dir))) {
        if (e->d_name[0] == '.') continue;
        struct stat st;
        if (fstatat(dirfd(dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        int isdir = S_ISDIR(st.st_mode);
        if (!isdir && (!files || !S_ISREG(st.st_mode))) continue; /* symlinks are never listed */
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            fsent *nv = realloc(v, cap * sizeof *nv);
            if (!nv) { oom = 1; break; }
            v = nv;
        }
        v[n].name = im_strdup(e->d_name);
        if (!v[n].name) { oom = 1; break; }
        v[n].dir = isdir;
        v[n].size = st.st_size;
        v[n].mtime_ns = (int64_t)APP_STAT_MTIM(st).tv_sec * 1000000000;
        v[n].readable = faccessat(dirfd(dir), e->d_name, isdir ? R_OK | X_OK : R_OK, 0) == 0;
        n++;
    }
    closedir(dir);
    if (oom) {
        for (size_t i = 0; i < n; i++) free(v[i].name);
        free(v);
        free(path);
        return internal(res);
    }
    if (n) qsort(v, n, sizeof *v, fs_cmp);
    im_jb b = {0};
    im_jb_raw(&b, "{\"path\":");
    im_jb_str(&b, path);
    im_jb_raw(&b, ",\"parent\":");
    if (*rel) {
        char *slash = strrchr(path, '/');
        im_jb_strn(&b, path, (size_t)(slash - path));
    } else {
        im_jb_raw(&b, "null"); /* the top of the inbox or of originals: nothing above is browsable */
    }
    im_jb_raw(&b, ",\"in_root\":");
    {
        const char *role = NULL, *folder = "";
        if (area == IM_AREA_ORIGINALS) {
            im_tiers *t = malloc(sizeof *t);
            if (t) {
                im_tiers_load(a, t);
                role = im_tiers_find(t, rel, &folder);
                in_root_json(&b, role, folder); /* folder points into rel, not into t */
                free(t);
            } else {
                b.oom = 1;
            }
        } else {
            in_root_json(&b, NULL, NULL);
        }
    }
    im_jb_raw(&b, ",\"entries\":[");
    size_t shown = n < IM_LIST_MAX ? n : IM_LIST_MAX;
    for (size_t i = 0; i < shown; i++) {
        im_jb_raw(&b, i ? ",{\"name\":" : "{\"name\":");
        im_jb_str(&b, v[i].name);
        im_jb_raw(&b, ",\"path\":");
        char *full = im_printf("%s/%s", path, v[i].name);
        im_jb_str(&b, full ? full : "");
        free(full);
        im_jb_fmt(&b, ",\"dir\":%s,\"size\":", v[i].dir ? "true" : "false");
        if (v[i].dir) im_jb_raw(&b, "null");
        else im_jb_fmt(&b, "%lld", (long long)v[i].size);
        im_jb_raw(&b, ",\"mtime\":");
        im_jb_time(&b, v[i].mtime_ns, 1);
        im_jb_fmt(&b, ",\"readable\":%s}", v[i].readable ? "true" : "false");
    }
    im_jb_fmt(&b, "],\"truncated\":%s}", n > IM_LIST_MAX ? "true" : "false");
    for (size_t i = 0; i < n; i++) free(v[i].name);
    free(v);
    free(path);
    return reply(res, 200, &b);
}

/* ---- GET /api/import/sources ---------------------------------------------------------------- */

static void source_json(im_jb *b, const char *kind, const char *label, const char *path) {
    struct statvfs sv;
    int ok = statvfs(path, &sv) == 0;
    im_jb_fmt(b, "{\"kind\":\"%s\",\"label\":", kind);
    im_jb_str(b, label);
    im_jb_raw(b, ",\"path\":");
    im_jb_str(b, path);
    im_jb_fmt(b, ",\"fs_type\":null,\"read_only\":%s,", access(path, W_OK) == 0 ? "false" : "true");
    if (ok)
        im_jb_fmt(b, "\"total_bytes\":%lld,\"free_bytes\":%lld}", (long long)sv.f_blocks * (long long)sv.f_frsize,
                  (long long)sv.f_bavail * (long long)sv.f_frsize);
    else
        im_jb_raw(b, "\"total_bytes\":null,\"free_bytes\":null}");
}

static int import_sources(app *a, const ok_request *req, ok_response *res) {
    int replied;
    static const char *const none[] = {NULL};
    if (check_query(req, res, none, &replied) || replied) return 0;
    if (G.go) { /* sources.go Sources: cards and drives, home, recent */
        im_jb b = {0};
        im_jb_raw(&b, "{\"sources\":[");
        if (im_go_sources_json(a, &b) != 0) { im_jb_free(&b); return internal(res); }
        im_jb_raw(&b, "]}");
        return reply(res, 200, &b);
    }
    char *inbox = im_printf("%s/inbox", G.root);
    if (!inbox) return internal(res);
    im_jb b = {0};
    im_jb_raw(&b, "{\"sources\":[");
    source_json(&b, "home", "Inbox", inbox);
    /* recent: sources of the last imports that still exist below the inbox */
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st = NULL;
    char *recent[5];
    int nr = 0;
    if (sqlite3_prepare_v2(a->db, "SELECT source FROM imports GROUP BY source ORDER BY max(seq) DESC LIMIT 20", -1, &st, NULL) == SQLITE_OK) {
        while (nr < 5 && sqlite3_step(st) == SQLITE_ROW) {
            const char *s = (const char *)sqlite3_column_text(st, 0);
            const char *rel;
            if (s && im_clean_abs(s) && im_area(G.root, s, &rel) == IM_AREA_INBOX && *rel)
                if ((recent[nr] = im_strdup(s))) nr++;
        }
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&a->mu);
    for (int i = 0; i < nr; i++) {
        const char *rel;
        im_area(G.root, recent[i], &rel);
        int fd = im_open_in(G.root, "inbox", rel, 'd');
        if (fd >= 0) {
            close(fd);
            im_jb_raw(&b, ",");
            source_json(&b, "recent", strrchr(recent[i], '/') + 1, recent[i]);
        }
        free(recent[i]);
    }
    im_jb_raw(&b, "]}");
    free(inbox);
    return reply(res, 200, &b);
}

/* ---- POST /api/import/scan ------------------------------------------------------------------- */

static int post_scan(app *a, const ok_request *req, ok_response *res) {
    static const char *const keys[] = {"source", "dest_folder", NULL};
    int rc = 0, replied;
    if (check_query(req, res, NULL, &replied) || replied) return 0;
    im_body jb;
    if (read_body(req, res, &jb, &rc) != 0) return rc;
    char *source = NULL, *dest = NULL, *go_folder = NULL;
    im_scan *s = NULL;
    if (unknown_fields(&jb, res, keys, &rc)) goto out;
    int t = im_body_get(&jb, "source", &source);
    if (t != IM_JT_STRING) { rc = bad(res, "source", "source is required"); goto out; }
    t = im_body_get(&jb, "dest_folder", &dest);
    if (t != IM_JT_STRING && t != IM_JT_MISSING && t != IM_JT_NULL) { rc = bad(res, "dest_folder", "dest_folder must be a string"); goto out; }
    if (!dest && !(dest = im_strdup(""))) { rc = internal(res); goto out; }
    if (!im_clean_abs(source)) { rc = bad(res, "source", "source must be an absolute, clean path"); goto out; }
    const char *role = NULL, *in_folder = "";
    const char *rel = "";
    int area = IM_AREA_OUTSIDE;
    if (G.go) { /* scan.go CheckSource: any readable directory but STATE, CACHE, temp, backup, previews */
        int c = im_go_check_source(a, source, &role, &go_folder);
        if (c == 409) {
            rc = fail(res, 409, "source_in_state", "source is inside STATE, CACHE, the temp directory, the backup root or the previews root",
                      NULL, NULL);
            goto out;
        }
        if (c < 0) { rc = fs_fail(res, -c, "source"); goto out; }
        if (go_folder) in_folder = go_folder;
    } else {
        area = im_area(G.root, source, &rel);
        if (area == IM_AREA_LOCAL) {
            rc = fail(res, 409, "source_in_state", "source is inside the library's state, cache, temp, export or backup", NULL, NULL);
            goto out;
        }
        if (area == IM_AREA_OUTSIDE) {
            rc = fail(res, 403, "fs_denied", "only the library's inbox and originals can be scanned", NULL, NULL);
            goto out;
        }
        int dfd = im_open_in(G.root, area == IM_AREA_INBOX ? "inbox" : "originals", rel, 'd');
        if (dfd < 0) { rc = fs_fail(res, -dfd, "source"); goto out; }
        close(dfd);
    }
    if (!im_valid_folder(dest, 1)) { rc = bad(res, "dest_folder", "dest_folder must be a library folder path"); goto out; }

    if (area == IM_AREA_ORIGINALS) {
        im_tiers *tiers = malloc(sizeof *tiers);
        if (!tiers) { rc = internal(res); goto out; }
        im_tiers_load(a, tiers);
        role = im_tiers_find(tiers, rel, &in_folder); /* a static name; in_folder points into rel */
        free(tiers);
    }
    s = calloc(1, sizeof *s);
    if (!s || !(s->source = im_strdup(source)) || !(s->dest = im_strdup(dest)) ||
        (role && !(s->in_root_folder = im_strdup(in_folder)))) {
        rc = internal(res);
        goto out;
    }
    s->in_root = role != NULL;
    s->in_root_role = role;
    pthread_mutex_lock(&G.mu);
    sweep_locked();
    int slot = -1;
    for (int i = 0; i < IM_MAX_SCANS && slot < 0; i++)
        if (!G.scans[i]) slot = i;
    if (slot < 0) { /* evict the oldest finished scan */
        for (int i = 0; i < IM_MAX_SCANS; i++)
            if (G.scans[i]->ended && (slot < 0 || G.scans[i]->ended < G.scans[slot]->ended)) slot = i;
        if (slot >= 0) drop_scan_locked(slot);
    }
    if (slot < 0) {
        pthread_mutex_unlock(&G.mu);
        rc = fail(res, 503, "unavailable", "too many scans are running", NULL, NULL);
        goto out;
    }
    snprintf(s->id, sizeof s->id, "sc_%04u", ++G.scan_seq);
    s->refs = 2; /* the registry and the job */
    G.scans[slot] = s;
    pthread_mutex_unlock(&G.mu);
    im_scan *mine = s;
    s = NULL;
    char refs[64];
    snprintf(refs, sizeof refs, "{\"scan_id\":\"%s\"}", mine->id); /* sc_NNNN: nothing to escape */
    long long jid = app_jobs_submit_refs(a->jobs, "import_scan", refs, im_scan_job, mine, im_scan_job_destroy);
    pthread_mutex_lock(&G.mu);
    if (jid <= 0) {
        mine->refs--; /* the job's reference */
        for (int i = 0; i < IM_MAX_SCANS; i++)
            if (G.scans[i] == mine) drop_scan_locked(i);
        pthread_mutex_unlock(&G.mu);
        rc = fail(res, 503, "unavailable", "the scan could not be started", NULL, NULL);
        goto out;
    }
    snprintf(mine->job_id, sizeof mine->job_id, IM_JOB_ID_FMT, jid);
    char body[160];
    snprintf(body, sizeof body, "{\"job_id\":\"%s\",\"scan_id\":\"%s\"}", mine->job_id, mine->id);
    pthread_mutex_unlock(&G.mu);
    rc = app_json(res, 202, body) < 0 ? -1 : 0;
out:
    if (s) {
        free(s->source); free(s->dest); free(s->in_root_folder);
        free(s);
    }
    free(source);
    free(dest);
    free(go_folder);
    im_body_close(&jb);
    return rc;
}

/* ---- GET /api/import/scan/{id} --------------------------------------------------------------- */

typedef struct fsum {
    const char *rel; /* dir of an item: rel[0..len) */
    size_t len;
    long c[5];
    int64_t bytes;
} fsum;

static int fsum_cmp(const void *pa, const void *pb) {
    const fsum *a = pa, *b = pb;
    size_t n = a->len < b->len ? a->len : b->len;
    int c = memcmp(a->rel, b->rel, n);
    return c ? c : (a->len < b->len ? -1 : a->len > b->len);
}

static const char *scan_state_name(int st) {
    switch (st) {
    case IM_SCAN_DONE: return "done";
    case IM_SCAN_FAILED: return "failed";
    case IM_SCAN_CANCELLED: return "cancelled";
    }
    return "running";
}

/* The scan object (G.mu held). Go builds it as a map (importapi scanObject), which
 * json.Marshal writes with sorted keys: bytes, counts, dest_folder, folders, ignored, in_root,
 * scan_id, source, space, state ("bytes" is a map too: to_import before total). min_free: the
 * inbox high-water mark (Go layout: config.json's, native: IM_MIN_FREE). */
static void scan_json(im_jb *b, im_scan *s, int64_t min_free) {
    long c[5] = {0};
    int64_t total = 0, to_import = 0;
    fsum *f = calloc(s->n_pub ? s->n_pub : 1, sizeof *f);
    size_t nf = 0;
    for (size_t i = 0; i < s->n_pub; i++) {
        im_item *it = &s->items[i];
        c[it->status]++;
        total += it->size;
        if (it->import) to_import += it->size;
        if (f) {
            const char *slash = strrchr(it->rel, '/');
            f[nf].rel = it->rel;
            f[nf].len = slash ? (size_t)(slash - it->rel) : 0;
            memset(f[nf].c, 0, sizeof f[nf].c);
            f[nf].c[it->status] = 1;
            f[nf].bytes = it->import ? it->size : 0;
            nf++;
        }
    }
    if (nf) qsort(f, nf, sizeof *f, fsum_cmp);
    long all = c[1] + c[2] + c[3] + c[4];
    im_jb_fmt(b, "{\"bytes\":{\"to_import\":%lld,\"total\":%lld}", (long long)to_import, (long long)total);
    im_jb_fmt(b, ",\"counts\":{\"total\":%ld,\"new\":%ld,\"duplicate\":%ld,\"damaged\":%ld,\"collision\":%ld}", all,
              c[IM_ST_NEW], c[IM_ST_DUPLICATE], c[IM_ST_DAMAGED], c[IM_ST_COLLISION]);
    im_jb_raw(b, ",\"dest_folder\":");
    im_jb_str(b, s->dest);
    im_jb_raw(b, ",\"folders\":[");
    for (size_t i = 0, k = 0; i < nf;) {
        fsum acc = f[i];
        size_t j = i + 1;
        for (; j < nf && fsum_cmp(&f[j], &acc) == 0; j++) {
            for (int q = 0; q < 5; q++) acc.c[q] += f[j].c[q];
            acc.bytes += f[j].bytes;
        }
        im_jb_raw(b, k++ ? ",{\"rel\":" : "{\"rel\":");
        im_jb_strn(b, acc.rel, acc.len);
        im_jb_fmt(b, ",\"new\":%ld,\"duplicate\":%ld,\"damaged\":%ld,\"collision\":%ld,\"bytes\":%lld}", acc.c[IM_ST_NEW],
                  acc.c[IM_ST_DUPLICATE], acc.c[IM_ST_DAMAGED], acc.c[IM_ST_COLLISION], (long long)acc.bytes);
        i = j;
    }
    im_jb_fmt(b, "],\"ignored\":%ld,\"in_root\":", s->ignored);
    in_root_json(b, s->in_root ? s->in_root_role : NULL, s->in_root_folder);
    im_jb_raw(b, ",\"scan_id\":");
    im_jb_str(b, s->id);
    im_jb_raw(b, ",\"source\":");
    im_jb_str(b, s->source);
    int64_t freeb = im_free_bytes(G.root);
    if (freeb < 0) freeb = 0;
    im_jb_fmt(b, ",\"space\":{\"inbox_free\":%lld,\"inbox_min_free\":%lld,\"fits\":%s}", (long long)freeb,
              (long long)min_free, freeb - to_import >= min_free ? "true" : "false");
    im_jb_fmt(b, ",\"state\":\"%s\"}", scan_state_name(s->state));
    free(f);
}

char *im_scan_result(im_scan *s) {
    im_jb b = {0};
    int64_t min_free = G.go ? im_go_inbox_min_free(G.a) : IM_MIN_FREE;
    pthread_mutex_lock(&G.mu);
    scan_json(&b, s, min_free);
    pthread_mutex_unlock(&G.mu);
    const char *t = im_jb_cstr(&b);
    char *out = t ? im_strdup(t) : NULL;
    im_jb_free(&b);
    return out;
}

static int get_scan(const ok_request *req, ok_response *res, const char *id) {
    int replied;
    if (check_query(req, res, NULL, &replied) || replied) return 0;
    im_scan *s = find_scan(id, NULL);
    if (!s) return no_scan(res, id);
    im_jb b = {0};
    /* Go layout: the high-water mark of config.json (ingest Space), the free space of STATE */
    int64_t min_free = G.go ? im_go_inbox_min_free(G.a) : IM_MIN_FREE;
    pthread_mutex_lock(&G.mu);
    scan_json(&b, s, min_free);
    pthread_mutex_unlock(&G.mu);
    im_scan_unref(s);
    return reply(res, 200, &b);
}

/* ---- GET /api/import/scan/{id}/items --------------------------------------------------------- */

static int parse_uint(const char *s, long long max, long long *out) {
    if (!*s || strlen(s) > 18) return -1;
    long long v = 0;
    for (const char *p = s; *p; p++) {
        if (!isdigit((unsigned char)*p)) return -1;
        v = v * 10 + (*p - '0');
    }
    if (v > max) return -1;
    *out = v;
    return 0;
}

static int get_items(const ok_request *req, ok_response *res, const char *id) {
    static const char *const allowed[] = {"status", "folder", "after", "limit", NULL};
    int rc = 0, replied;
    if (check_query(req, res, allowed, &replied) || replied) return 0;
    char status[128], after[32], limit_s[16];
    char *folder = malloc(PATH_MAX);
    if (!folder) return internal(res);
    int want[5] = {0}, any = 0, by_folder = 0;
    long long limit = 200, start = 0;
    int k = query_value(req, res, "status", status, sizeof status, &rc);
    if (k < 0) goto out;
    if (k == 0) {
        for (char *p = status, *next; p; p = next) {
            next = strchr(p, ',');
            if (next) *next++ = 0;
            int st = strcmp(p, "new") == 0 ? IM_ST_NEW : strcmp(p, "duplicate") == 0 ? IM_ST_DUPLICATE
                   : strcmp(p, "collision") == 0 ? IM_ST_COLLISION : strcmp(p, "damaged") == 0 ? IM_ST_DAMAGED : 0;
            if (!st) { rc = bad(res, "status", "status must be a comma list of new, duplicate, collision, damaged"); goto out; }
            want[st] = any = 1;
        }
    }
    k = query_value(req, res, "limit", limit_s, sizeof limit_s, &rc);
    if (k < 0) goto out;
    if (k == 0 && (parse_uint(limit_s, 1000, &limit) != 0 || limit < 1)) {
        rc = bad(res, "limit", "limit must be between 1 and 1000");
        goto out;
    }
    k = query_value(req, res, "folder", folder, PATH_MAX, &rc);
    if (k < 0) goto out;
    by_folder = k == 0;
    k = query_value(req, res, "after", after, sizeof after, &rc);
    if (k < 0) goto out;
    if (k == 0 && *after && (after[0] != 'i' || parse_uint(after + 1, 1LL << 40, &start) != 0)) {
        rc = bad(res, "after", "after must be a cursor from a previous page");
        goto out;
    }
    im_scan *s = find_scan(id, NULL);
    if (!s) { rc = no_scan(res, id); goto out; }
    im_jb b = {0};
    im_jb_raw(&b, "{\"items\":[");
    long long shown = 0, next = -1;
    size_t flen = strlen(folder);
    pthread_mutex_lock(&G.mu);
    for (size_t i = (size_t)start; i < s->n_pub; i++) {
        im_item *it = &s->items[i];
        if (any && !want[it->status]) continue;
        if (by_folder) {
            const char *slash = strrchr(it->rel, '/');
            size_t dl = slash ? (size_t)(slash - it->rel) : 0;
            if (dl != flen || strncmp(it->rel, folder, dl) != 0) continue;
        }
        if (shown == limit) { next = (long long)i; break; }
        im_jb_fmt(&b, "%s{\"index\":%zu,\"rel\":", shown ? "," : "", i);
        im_jb_str(&b, it->rel);
        im_jb_raw(&b, ",\"name\":");
        im_jb_str(&b, it->name);
        im_jb_fmt(&b, ",\"size\":%lld,\"mtime\":", (long long)it->size);
        im_jb_time(&b, it->mtime_ns, 0);
        im_jb_fmt(&b, ",\"kind\":\"%s\",\"status\":\"%s\",\"damaged\":", im_format_kind(it->fmt), im_status_name(it->status));
        im_jb_str(&b, im_damaged_name(it->damaged));
        im_jb_raw(&b, ",\"duplicate_of\":");
        if (it->dup_of) im_jb_fmt(&b, "%lld", (long long)it->dup_of);
        else im_jb_raw(&b, "null");
        im_jb_raw(&b, ",\"dest_name\":");
        im_jb_str(&b, it->dest_name ? it->dest_name : "");
        im_jb_fmt(&b, ",\"import\":%s,\"preview\":%s}", it->import ? "true" : "false", it->preview ? "true" : "false");
        shown++;
    }
    pthread_mutex_unlock(&G.mu);
    im_scan_unref(s);
    if (next >= 0) im_jb_fmt(&b, "],\"next\":\"i%lld\"}", next);
    else im_jb_raw(&b, "],\"next\":null}");
    rc = reply(res, 200, &b);
out:
    free(folder);
    return rc;
}

/* ---- GET /img/scan/{id}/{index} ----------------------------------------------------------------- */

static int scan_thumb(const ok_request *req, ok_response *res, const char *id, const char *index) {
    int replied;
    if (check_query(req, res, NULL, &replied) || replied) return 0;
    im_scan *s = find_scan(id, NULL);
    if (!s) return no_scan(res, id);
    long long idx = -1;
    char *rel = NULL;
    int fmt = IM_FMT_OTHER, area = IM_AREA_INBOX;
    const char *srcrel = "";
    pthread_mutex_lock(&G.mu);
    if (parse_uint(index, 1LL << 40, &idx) == 0 && (size_t)idx < s->n_pub && s->items[idx].preview) {
        if (G.go) /* the absolute path below the source */
            rel = strcmp(s->source, "/") == 0 ? im_printf("/%s", s->items[idx].rel) : im_printf("%s/%s", s->source, s->items[idx].rel);
        else {
            area = im_area(G.root, s->source, &srcrel);
            rel = *srcrel ? im_printf("%s/%s", srcrel, s->items[idx].rel) : im_strdup(s->items[idx].rel);
        }
        fmt = s->items[idx].fmt;
    }
    pthread_mutex_unlock(&G.mu);
    uint8_t *jpg = NULL;
    size_t n = 0;
    if (rel) {
        int fd = G.go ? im_go_open(rel, 'f') : im_open_in(G.root, area == IM_AREA_ORIGINALS ? "originals" : "inbox", rel, 'f');
        if (fd >= 0) {
            if (im_scan_thumb(fd, fmt, &jpg, &n) != 0) jpg = NULL;
            close(fd);
        }
    }
    free(rel);
    im_scan_unref(s);
    if (!jpg) return fail(res, 404, "no_preview", "no preview for this file", NULL, NULL);
    int rc = ok_res_bytes(res, 200, "image/jpeg", jpg, n);
    free(jpg);
    return rc < 0 ? -1 : 0;
}

/* ---- POST /api/import ------------------------------------------------------------------------- */

/* After a restore (app.h "restore reconcile") the catalog is older than the tier roots: nothing
 * is imported into them until a complete verify of both found nothing. 1 when refused (answered). */
static int reconcile_held(app *a, ok_response *res, int *rc) {
    app_reconcile r;
    pthread_mutex_lock(&a->mu);
    app_reconcile_locked(a->db, &r);
    pthread_mutex_unlock(&a->mu);
    if (!r.needed) return 0;
    *rc = fail(res, 409, "reconcile_needed",
               "importing is held: a restore installed an older catalog. Verify both tier roots (POST /api/storage/verify); "
               "imports resume when a complete verify finds nothing", NULL, NULL);
    return 1;
}

static int post_import(app *a, const ok_request *req, ok_response *res) {
    static const char *const keys[] = {"scan_id", "exclude", NULL};
    int rc = 0, replied;
    if (check_query(req, res, NULL, &replied) || replied) return 0;
    im_body jb;
    if (read_body(req, res, &jb, &rc) != 0) return rc;
    char *scan_id = NULL, **ex = NULL, *msg = NULL;
    size_t nex = 0;
    im_scan *s = NULL;
    if (unknown_fields(&jb, res, keys, &rc)) goto out;
    if (im_body_get(&jb, "scan_id", &scan_id) != IM_JT_STRING) { rc = bad(res, "scan_id", "scan_id is required"); goto out; }
    int t = im_body_get(&jb, "exclude", NULL);
    if (t == IM_JT_ARRAY) {
        if (im_body_strings(&jb, "exclude", &ex, &nex) != 0) { rc = bad(res, "exclude", "exclude must be a list of rel paths"); goto out; }
    } else if (t != IM_JT_MISSING && t != IM_JT_NULL) {
        rc = bad(res, "exclude", "exclude must be a list of rel paths");
        goto out;
    }
    if (reconcile_held(a, res, &rc)) goto out;
    s = find_scan(scan_id, NULL);
    if (!s) { rc = no_scan(res, scan_id); goto out; }
    pthread_mutex_lock(&G.mu);
    int state = s->state;
    long long running = G.import_job;
    pthread_mutex_unlock(&G.mu);
    if (state != IM_SCAN_DONE) { rc = fail(res, 409, "scan_not_ready", "the scan has not finished", NULL, NULL); goto out; }
    if (running) { rc = job_running(res, running, "an import", "import"); goto out; }
    /* The native daemon has no inbox staging (docs/API.md 7 copies to the inbox and stores
     * later): an import copies straight into the working tier root, so that root must be
     * online. Nothing is planned or copied otherwise. */
    char tierdir[PATH_MAX];
    /* (Go layout: an offline working root is not an error, docs/API.md 7: the import copies to the
     * inbox and the store operations wait for the root.) */
    int tr = G.go ? IM_TIER_ONLINE : im_tier_dir(a, "working", tierdir, sizeof tierdir);
    if (tr != IM_TIER_ONLINE) { rc = root_offline(res, "working", tr); goto out; }
    /* Reserve the import slot before writing the plan, so two requests cannot both plan. */
    pthread_mutex_lock(&G.mu);
    if (G.import_job) {
        running = G.import_job;
        pthread_mutex_unlock(&G.mu);
        rc = job_running(res, running, "an import", "import");
        goto out;
    }
    unsigned gen = ++G.import_gen;
    G.import_job = -1;
    pthread_mutex_unlock(&G.mu);
    char import_id[24] = "";
    const char *param = NULL;
    int st = im_prepare(a, s, ex, nex, import_id, &param, &msg);
    long long jid = 0;
    if (st == 0) {
        im_jobarg *arg = jobarg(gen, import_id);
        char *refs = import_refs(import_id, s->id);
        jid = arg && refs ? app_jobs_submit_refs(a->jobs, "import", refs, import_fn(), arg, im_import_arg_free) : 0;
        if (jid <= 0) free(arg);
        free(refs);
    }
    pthread_mutex_lock(&G.mu);
    if (G.import_gen == gen && G.import_job == -1) G.import_job = jid > 0 ? jid : 0;
    if (st == 0 && jid > 0) /* docs/API.md 7: a scan is kept until it is imported */
        for (int i = 0; i < IM_MAX_SCANS; i++)
            if (G.scans[i] == s) drop_scan_locked(i);
    pthread_mutex_unlock(&G.mu);
    if (st == 400) rc = bad(res, param, msg ? msg : "bad request");
    else if (st != 0) rc = internal(res);
    else if (jid <= 0) rc = fail(res, 503, "unavailable", "the import is recorded and starts with the next start of the daemon", NULL, NULL);
    else {
        char body[128], jids[32];
        snprintf(jids, sizeof jids, IM_JOB_ID_FMT, jid);
        snprintf(body, sizeof body, "{\"import_id\":\"%s\",\"job_id\":\"%s\"}", import_id, jids); /* Go: a map, keys sorted */
        rc = app_json(res, 202, body) < 0 ? -1 : 0;
    }
out:
    if (s) im_scan_unref(s);
    free(scan_id);
    free(msg);
    im_strings_free(ex, nex);
    im_body_close(&jb);
    return rc;
}

/* ---- POST /api/import/in-place --------------------------------------------------------------- */

static int post_in_place(app *a, const ok_request *req, ok_response *res) {
    static const char *const keys[] = {"folder", "tier", NULL};
    int rc = 0, replied;
    if (check_query(req, res, NULL, &replied) || replied) return 0;
    im_body jb;
    if (read_body(req, res, &jb, &rc) != 0) return rc;
    char *folder = NULL, *tier = NULL;
    if (unknown_fields(&jb, res, keys, &rc)) goto out;
    if (im_body_get(&jb, "folder", &folder) != IM_JT_STRING) { rc = bad(res, "folder", "folder is required"); goto out; }
    if (!im_valid_folder(folder, 1)) { rc = bad(res, "folder", "folder must be a library folder path"); goto out; }
    int t = im_body_get(&jb, "tier", &tier);
    int mask = 0;
    if (t == IM_JT_MISSING || t == IM_JT_NULL) mask = 3;
    else if (t == IM_JT_STRING && strcmp(tier, "working") == 0) mask = 1;
    else if (t == IM_JT_STRING && strcmp(tier, "picked") == 0) mask = 2;
    if (!mask) {
        rc = bad(res, "tier", "tier must be working, picked or null");
        goto out;
    }
    if (reconcile_held(a, res, &rc)) goto out;
    if (G.go) {
        /* reconcile validFolder: no segment starting with '.' */
        for (const char *seg = folder; seg && *seg; seg = strchr(seg, '/') ? strchr(seg, '/') + 1 : NULL)
            if (*seg == '.') { rc = bad(res, "folder", "folder must be a library folder path"); goto out; }
        /* postImportInPlace: every asked root (null: both) must be online. An okdisk:// tier root
         * is online only when its endpoint is authorized (--okdisk) and its marker is this
         * library's; the job then reads it through the OKDisk client (im_go.c). */
        static const char *const names[2] = {"working", "picked"};
        for (int i = 0; i < 2; i++) {
            if (!(mask & (1 << i))) continue;
            app_root r;
            if (app_root_get(a, names[i], &r) != 0) { rc = internal(res); goto out; }
            if (r.state != APP_ROOT_ONLINE) {
                char m[96];
                snprintf(m, sizeof m, "the %s root is not online", names[i]);
                rc = fail(res, 503, "root_offline", m, "root", names[i]);
                goto out;
            }
        }
    } else
    /* A named tier must be online; null means every configured tier root, each online. */
    {
        static const char *const names[2] = {"working", "picked"};
        int want = 0;
        for (int i = 0; i < 2; i++) {
            if (!(mask & (1 << i))) continue;
            char tierdir[PATH_MAX];
            int tr = im_tier_dir(a, names[i], tierdir, sizeof tierdir);
            if (tr == IM_TIER_UNSET && mask == 3) continue; /* null: an unset root is not asked for */
            if (tr != IM_TIER_ONLINE) { rc = root_offline(res, names[i], tr); goto out; }
            want |= 1 << i;
        }
        if (!want) { rc = root_offline(res, "working", IM_TIER_UNSET); goto out; }
        mask = want;
    }
    char *argtext = im_printf("%d%s", mask, folder);
    if (!argtext) { rc = internal(res); goto out; }
    pthread_mutex_lock(&G.mu);
    long long running = G.inplace_job;
    unsigned gen = 0;
    if (!running) {
        gen = ++G.inplace_gen;
        G.inplace_job = -1;
    }
    pthread_mutex_unlock(&G.mu);
    if (running) { free(argtext); rc = job_running(res, running, "a import_in_place", "import_in_place"); goto out; }
    im_jobarg *arg = jobarg(gen, argtext);
    free(argtext);
    long long jid = arg ? app_jobs_submit(a->jobs, "import_in_place", G.go ? im_go_inplace_job : im_inplace_job, arg, im_inplace_arg_free) : 0;
    if (jid <= 0) free(arg);
    pthread_mutex_lock(&G.mu);
    if (G.inplace_gen == gen && G.inplace_job == -1) G.inplace_job = jid > 0 ? jid : 0;
    pthread_mutex_unlock(&G.mu);
    if (jid <= 0) { rc = fail(res, 503, "unavailable", "add in place could not be started", NULL, NULL); goto out; }
    char body[64];
    snprintf(body, sizeof body, "{\"job_id\":\"" IM_JOB_ID_FMT "\"}", jid);
    rc = app_json(res, 202, body) < 0 ? -1 : 0;
out:
    free(folder);
    free(tier);
    im_body_close(&jb);
    return rc;
}

/* ---- POST /api/import/upload?name=LEAF ------------------------------------------------------------ */

/* Does the start of the body look like the format its name says? */
static int looks_like(int fmt, const uint8_t *h, size_t n) {
    int tiff = n >= 4 && ((h[0] == 'I' && h[1] == 'I' && h[2] == 42 && h[3] == 0) || (h[0] == 'M' && h[1] == 'M' && h[2] == 0 && h[3] == 42));
    if (fmt == IM_FMT_JPEG) return n >= 3 && h[0] == 0xFF && h[1] == 0xD8 && h[2] == 0xFF;
    if (fmt == IM_FMT_TIFF) return tiff;
    if (fmt != IM_FMT_RAW) return 0;
    return tiff || (n >= 4 && (memcmp(h, "IIU\0", 4) == 0 || memcmp(h, "IIRO", 4) == 0 || memcmp(h, "IIRS", 4) == 0 ||
                              memcmp(h, "MMOR", 4) == 0 || memcmp(h, "FOVb", 4) == 0 || memcmp(h, "\0MRM", 4) == 0 ||
                              memcmp(h, "II\x1a\0", 4) == 0)) ||
           (n >= 8 && memcmp(h, "FUJIFILM", 8) == 0) || (n >= 8 && memcmp(h + 4, "ftyp", 4) == 0);
}

static int post_upload(const ok_request *req, ok_response *res) {
    static const char *const allowed[] = {"name", NULL};
    static unsigned seq;
    int rc = 0, replied;
    if (check_query(req, res, allowed, &replied) || replied) return 0;
    char name[1024];
    int k = query_value(req, res, "name", name, sizeof name, &rc);
    if (k < 0) return rc;
    if (k == 1) return bad(res, "name", "name is required");
    if (!im_valid_name(name)) return bad(res, "name", "name must be a valid file name (no '/', not starting with '.')");
    int fmt = im_format_of(name);
    if (fmt != IM_FMT_JPEG && fmt != IM_FMT_RAW && fmt != IM_FMT_TIFF)
        return bad(res, "name", "name must have the extension of a RAW, JPEG or TIFF file");
    char ct[128];
    if (ok_req_header(req, "Content-Type", ct, sizeof ct) == OK_PARAM_OK) {
        size_t n = strcspn(ct, ";");
        while (n > 0 && (ct[n - 1] == ' ' || ct[n - 1] == '\t')) n--;
        if (!((n == 24 && strncasecmp(ct, "application/octet-stream", 24) == 0) || (n > 6 && strncasecmp(ct, "image/", 6) == 0)))
            return fail(res, 415, "unsupported_media_type", "the body must be sent as application/octet-stream or image/*", NULL, NULL);
    }
    int body = ok_req_body_fd(req);
    size_t size = ok_req_body_size(req);
    if (body < 0 || size == 0) return bad(res, "body", "the body must be the image file");
    uint8_t head[16];
    ssize_t hn = pread(body, head, sizeof head, 0);
    if (hn <= 0 || !looks_like(fmt, head, (size_t)hn)) return bad(res, "body", "the body is not a file of the format its name says");
    int64_t freeb = im_free_bytes(G.root);
    if (freeb >= 0 && freeb - (int64_t)size < IM_MIN_FREE) return fail(res, 507, "no_space", "not enough free space for the file", NULL, NULL);
    int tmp = im_mkdirs_in(G.root, "temp", "");
    int inbox = im_open_in(G.root, "inbox", "", 'd');
    if (tmp < 0 || inbox < 0) {
        if (tmp >= 0) close(tmp);
        if (inbox >= 0) close(inbox);
        return internal(res);
    }
    char part[64];
    snprintf(part, sizeof part, "upload-%ld-%u.part", (long)getpid(), __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED));
    uint8_t sha[32];
    int64_t copied = 0;
    int c = im_copy_hash(body, tmp, part, (int64_t)size, sha, &copied, NULL);
    if (c == 0 && copied != (int64_t)size) c = -IM_E_IO;
    if (c == 0) {
        if (linkat(tmp, part, inbox, name, 0) != 0) c = errno == EEXIST ? -IM_E_EXISTS : -IM_E_IO;
        unlinkat(tmp, part, 0);
        if (c == 0) im_fsync_dir(inbox);
    }
    close(tmp);
    close(inbox);
    if (c == -IM_E_EXISTS) return fail(res, 409, "dest_exists", "the inbox already has a file of that name", "param", "name");
    if (c == -IM_E_SPACE) return fail(res, 507, "no_space", "not enough free space for the file", NULL, NULL);
    if (c != 0) return internal(res);
    char hex[65];
    im_hex(sha, 32, hex);
    im_jb b = {0};
    im_jb_raw(&b, "{\"name\":");
    im_jb_str(&b, name);
    im_jb_raw(&b, ",\"path\":");
    char *path = im_printf("%s/inbox/%s", G.root, name);
    im_jb_str(&b, path ? path : "");
    free(path);
    im_jb_fmt(&b, ",\"size\":%lld,\"sha256\":\"%s\"}", (long long)size, hex);
    return reply(res, 200, &b);
}

/* ---- routing ------------------------------------------------------------------------------------ */

static int method_not_allowed(ok_response *res) {
    return fail(res, 405, "method_not_allowed", "method not allowed", NULL, NULL);
}

int import_handle(app *a, const ok_request *req, ok_response *res) {
    const char *path = ok_req_path(req), *method = ok_req_method(req);
    if (!path || !method) return 1;
    int get = strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0;
    int post = strcmp(method, "POST") == 0;
    enum { R_NONE, R_FSLIST, R_SOURCES, R_SCAN, R_IMPORT, R_INPLACE, R_UPLOAD, R_SCANGET, R_ITEMS, R_THUMB } r = R_NONE;
    char id[80] = "", idx[32] = "";
    int want_get = 1;
    if (strcmp(path, "/api/fs/list") == 0) r = R_FSLIST;
    else if (strcmp(path, "/api/import/sources") == 0) r = R_SOURCES;
    else if (strcmp(path, "/api/import/scan") == 0) r = R_SCAN, want_get = 0;
    else if (strcmp(path, "/api/import") == 0) r = R_IMPORT, want_get = 0;
    else if (strcmp(path, "/api/import/in-place") == 0) r = R_INPLACE, want_get = 0;
    else if (strcmp(path, "/api/import/upload") == 0) r = R_UPLOAD, want_get = 0;
    else if (strncmp(path, "/api/import/scan/", 17) == 0) {
        const char *p = path + 17, *slash = strchr(p, '/');
        size_t l = slash ? (size_t)(slash - p) : strlen(p);
        if (l == 0 || l >= sizeof id) return 1;
        memcpy(id, p, l);
        if (!slash) r = R_SCANGET;
        else if (strcmp(slash, "/items") == 0) r = R_ITEMS;
        else return 1;
    } else if (strncmp(path, "/img/scan/", 10) == 0) {
        const char *p = path + 10, *slash = strchr(p, '/');
        if (!slash || slash == p || (size_t)(slash - p) >= sizeof id || strchr(slash + 1, '/') || !slash[1] ||
            strlen(slash + 1) >= sizeof idx)
            return 1;
        memcpy(id, p, (size_t)(slash - p));
        strcpy(idx, slash + 1);
        r = R_THUMB;
    }
    if (r == R_NONE) return 1;
    /* Go layout: okphotosd has no upload route; answered as its router answers an unknown path
     * (main.c would say 503 for anything below /api/import while another module is gated). */
    if (r == R_UPLOAD && a->layout == APP_LAYOUT_GO)
        return fail(res, 404, "not_found", "no such path: /api/import/upload", NULL, NULL);
    if (want_get ? !get : !post) return method_not_allowed(res);
    if (im_init(a) != 0) return internal(res);
    switch (r) {
    case R_FSLIST: return fs_list(a, req, res);
    case R_SOURCES: return import_sources(a, req, res);
    case R_SCAN: return post_scan(a, req, res);
    case R_IMPORT: return post_import(a, req, res);
    case R_INPLACE: return post_in_place(a, req, res);
    case R_UPLOAD: return post_upload(req, res);
    case R_SCANGET: return get_scan(req, res, id);
    case R_ITEMS: return get_items(req, res, id);
    case R_THUMB: return scan_thumb(req, res, id, idx);
    default: return 1;
    }
}
