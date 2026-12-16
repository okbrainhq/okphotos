#!/bin/sh
# native/tests/storage.sh - focused tests of the native storage engine (native/storage.c, st_*.c).
#
#   sh native/tests/storage.sh            from the repo root
#
# 1. Unit mode (always): compiles storage.c and st_*.c against scratch stand-ins for app.h,
#    <ok/ok.h> and <ok/jobs.h> under build/native-storage-test/ (ignored by git; the real headers
#    come from the parallel app work), with ASan/UBSan, and drives storage_handle /
#    storage_recover directly on generated, marked roots below a fresh scratch ROOT. Nothing
#    outside that scratch directory is read or written (the catalog schema is the repo's own
#    internal/catalog/migrations).
# 2. HTTP mode (when $BIN is set): makes a fresh ROOT with `make native-init ROOT=...` when that
#    target exists, runs "$BIN" --root ROOT --port 0, reads the URL from its first stdout line
#    and checks the storage endpoints over HTTP with curl. Skipped (and said so) without $BIN.
#
# Needs cc, libsqlite3; HTTP mode also curl. No network, no installs, Linux only.
set -eu

here=$(cd "$(dirname "$0")/../.." && pwd)
cd "$here"
T=$here/build/native-storage-test
rm -rf "$T"
mkdir -p "$T/include/ok"
CC=${CC:-cc}

# ---- scratch declarations (the parallel app.h is not visible yet) --------------------------
cat > "$T/include/ok/ok.h" <<'EOF'
/* scratch stand-in for the OkCore SDK header: only what storage uses */
#ifndef OK_OK_H
#define OK_OK_H
#include <stddef.h>
#define OK_COUNTOF(a) (sizeof(a) / sizeof((a)[0]))
enum { OK_PARAM_OK = 0, OK_PARAM_MISSING = 1, OK_PARAM_INVALID = -1, OK_PARAM_TOO_LONG = -2 };
typedef struct ok_request ok_request;
typedef struct ok_response ok_response;
const char *ok_req_method(const ok_request *req);
const char *ok_req_path(const ok_request *req);
const char *ok_req_query(const ok_request *req);
int ok_req_param(const ok_request *req, const char *key, char *out, size_t cap, size_t *out_len);
#endif
EOF
cat > "$T/include/ok/jobs.h" <<'EOF'
#ifndef OK_JOBS_H
#define OK_JOBS_H
typedef struct ok_jobs ok_jobs;
typedef struct ok_job ok_job;
long long ok_jobs_submit(ok_jobs *, const char *kind, int (*fn)(ok_job *, void *), void *arg, void (*destroy)(void *));
int ok_job_cancelled(ok_job *);
void ok_job_progress(ok_job *, unsigned done, unsigned total, const char *message);
#endif
EOF
cat > "$T/include/app.h" <<'EOF'
#ifndef APP_H
#define APP_H
#include <ok/ok.h>
#include <ok/jobs.h>
#include <sqlite3.h>
#include <pthread.h>
typedef struct app { const char *root; sqlite3 *db; pthread_mutex_t mu; ok_jobs *jobs; } app;
int app_body(const ok_request *, char **out, size_t limit);
int app_error(ok_response *, int status, const char *code, const char *msg);
int app_json(ok_response *, int status, const char *json);
#endif
EOF

# ---- the harness: fake host + jobs, scenarios ------------------------------------------------
cat > "$T/harness.c" <<'EOF'
#define _GNU_SOURCE
#include "app.h"
#include "st_internal.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct ok_request { const char *method, *path, *query, *body; };
struct ok_response { int status; char *body; };
const char *ok_req_method(const ok_request *r) { return r->method; }
const char *ok_req_path(const ok_request *r) { return r->path; }
const char *ok_req_query(const ok_request *r) { return r->query ? r->query : ""; }
int ok_req_param(const ok_request *r, const char *key, char *out, size_t cap, size_t *n) {
    const char *q = ok_req_query(r);
    size_t kl = strlen(key);
    out[0] = 0;
    while (*q) {
        const char *e = strchr(q, '&');
        size_t seg = e ? (size_t)(e - q) : strlen(q);
        if (seg > kl && !strncmp(q, key, kl) && q[kl] == '=') {
            size_t o = 0;
            for (size_t i = kl + 1; i < seg; i++) {
                char c = q[i];
                if (c == '+') c = ' ';
                else if (c == '%' && i + 2 < seg + 1) { char h[3] = {q[i + 1], q[i + 2], 0}; c = (char)strtol(h, NULL, 16); i += 2; }
                if (o + 1 >= cap) return OK_PARAM_TOO_LONG;
                out[o++] = c;
            }
            out[o] = 0;
            if (n) *n = o;
            return OK_PARAM_OK;
        }
        q += seg;
        if (*q) q++;
    }
    return OK_PARAM_MISSING;
}
int app_body(const ok_request *r, char **out, size_t limit) {
    *out = NULL;
    if (!r->body || strlen(r->body) > limit) return -1;
    sj *v = sj_parse(r->body, strlen(r->body));
    if (!v) return -1;
    sj_free(v);
    *out = strdup(r->body);
    return 0;
}
int app_json(ok_response *res, int status, const char *json) {
    free(res->body);
    res->status = status;
    res->body = strdup(json);
    return 0;
}
int app_error(ok_response *res, int status, const char *code, const char *msg) {
    sb b; sb_init(&b);
    sb_puts(&b, "{\"error\":"); sb_jstr(&b, code); sb_puts(&b, ",\"message\":"); sb_jstr(&b, msg); sb_puts(&b, "}");
    char *s = sb_take(&b);
    int r = app_json(res, status, s);
    free(s);
    return r;
}

/* ---- fake jobs: one thread per job ---- */
struct ok_job { ok_jobs *js; long long id; volatile int cancel, done; int rc, joined; char kind[32]; char msg[2048];
                int (*fn)(ok_job *, void *); void *arg; void (*destroy)(void *); pthread_t th; };
struct ok_jobs { pthread_mutex_t mu; pthread_cond_t cv; ok_job *j[256]; int n; long long next; int refuse; };
static void *job_main(void *p) {
    ok_job *j = p;
    j->rc = j->fn(j, j->arg);
    if (j->destroy) j->destroy(j->arg);
    pthread_mutex_lock(&j->js->mu);
    j->done = 1;
    pthread_cond_broadcast(&j->js->cv);
    pthread_mutex_unlock(&j->js->mu);
    return NULL;
}
long long ok_jobs_submit(ok_jobs *js, const char *kind, int (*fn)(ok_job *, void *), void *arg, void (*destroy)(void *)) {
    pthread_mutex_lock(&js->mu);
    if (js->refuse || js->n == 256) { pthread_mutex_unlock(&js->mu); return -1; }
    ok_job *j = calloc(1, sizeof *j);
    j->js = js; j->id = ++js->next; j->fn = fn; j->arg = arg; j->destroy = destroy;
    snprintf(j->kind, sizeof j->kind, "%s", kind);
    js->j[js->n++] = j;
    pthread_mutex_unlock(&js->mu);
    pthread_create(&j->th, NULL, job_main, j);
    return j->id;
}
int ok_job_cancelled(ok_job *j) { return j->cancel; }
void ok_job_progress(ok_job *j, unsigned done, unsigned total, const char *m) {
    (void)done; (void)total;
    pthread_mutex_lock(&j->js->mu);
    snprintf(j->msg, sizeof j->msg, "%s", m ? m : "");
    pthread_mutex_unlock(&j->js->mu);
}
static ok_job *job_by_id(ok_jobs *js, long long id) {
    for (int i = 0; i < js->n; i++) if (js->j[i]->id == id) return js->j[i];
    return NULL;
}
static void join1(ok_job *j) { if (j && !j->joined) { pthread_join(j->th, NULL); j->joined = 1; } }
static void wait_all(ok_jobs *js) {
    /* jobs may submit jobs: loop until every job is joined */
    for (int i = 0; i < js->n; i++) join1(js->j[i]);
}
static void wait_job(ok_jobs *js, long long id) { join1(job_by_id(js, id)); }

/* ---- test helpers ---- */
static int fails, checks;
static app A;
static ok_jobs J;
static char ROOT[4096];
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static ok_response R;
static int call(const char *method, const char *path, const char *query, const char *body) {
    ok_request q = {method, path, query, body};
    free(R.body); R.body = NULL; R.status = 0;
    int rc = storage_handle(&A, &q, &R);
    if (rc == 1) return -100;
    if (rc < 0) return -1;
    return R.status;
}
static sj *J_; /* last parsed body */
static const sj *body(void) { sj_free(J_); J_ = R.body ? sj_parse(R.body, strlen(R.body)) : NULL; return J_; }
static const sj *path(const sj *v, const char *p) { /* "a.b.0.c" */
    char buf[256]; snprintf(buf, sizeof buf, "%s", p);
    for (char *t = strtok(buf, "."); t && v; t = strtok(NULL, ".")) {
        if (v->t == SJ_ARR) { size_t i = (size_t)atoi(t); v = i < v->n ? &v->v[i] : NULL; }
        else v = sj_get(v, t);
    }
    return v;
}
static long long num(const char *p) { const sj *v = path(body(), p); return v && v->t == SJ_NUM ? v->i : -999; }
static const char *str(const char *p) { const sj *v = path(body(), p); return v && v->t == SJ_STR ? v->s : NULL; }
static int isnull(const char *p) { const sj *v = path(body(), p); return v && v->t == SJ_NULL; }
static long long jobnum(void) { const char *s = str("job_id"); return s ? atoll(s + 2) : -1; }

static void sh(const char *fmt, ...) {
    char cmd[8192]; va_list ap; va_start(ap, fmt); vsnprintf(cmd, sizeof cmd, fmt, ap); va_end(ap);
    if (system(cmd) != 0) { fprintf(stderr, "command failed: %s\n", cmd); exit(2); }
}
static void sql(const char *fmt, ...) {
    char q[8192]; va_list ap; va_start(ap, fmt); vsnprintf(q, sizeof q, fmt, ap); va_end(ap);
    pthread_mutex_lock(&A.mu);
    char *e = NULL;
    if (sqlite3_exec(A.db, q, NULL, NULL, &e) != SQLITE_OK) { fprintf(stderr, "sql %s: %s\n", q, e); exit(2); }
    pthread_mutex_unlock(&A.mu);
}
static long long q1(const char *fmt, ...) {
    char q[4096]; va_list ap; va_start(ap, fmt); vsnprintf(q, sizeof q, fmt, ap); va_end(ap);
    pthread_mutex_lock(&A.mu);
    int ok; long long v = st_scalar_locked(A.db, q, 0, &ok);
    pthread_mutex_unlock(&A.mu);
    return ok ? v : -999;
}
static char *qs(const char *fmt, ...) {
    char q[4096]; va_list ap; va_start(ap, fmt); vsnprintf(q, sizeof q, fmt, ap); va_end(ap);
    pthread_mutex_lock(&A.mu);
    sqlite3_stmt *s = NULL; char *v = NULL;
    if (sqlite3_prepare_v2(A.db, q, -1, &s, NULL) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) v = st_col_dup(s, 0);
    sqlite3_finalize(s);
    pthread_mutex_unlock(&A.mu);
    return v;
}
static int exists(const char *rel) { char p[8192]; struct stat s; snprintf(p, sizeof p, "%s/%s", ROOT, rel); return lstat(p, &s) == 0; }
static void writef(const char *rel, const char *content, size_t n) {
    char p[8192]; snprintf(p, sizeof p, "%s/%s", ROOT, rel);
    FILE *f = fopen(p, "wb"); if (!f) { perror(p); exit(2); }
    fwrite(content, 1, n, f); fclose(f);
}
static void sha_of(const char *data, size_t n, char hex[65]) {
    st_sha256 c; uint8_t d[32]; st_sha256_init(&c); st_sha256_update(&c, data, n); st_sha256_final(&c, d); st_hex(d, 32, hex);
}
static int folder_id(const char *path) {
    long long id = q1("SELECT id FROM folders WHERE path = '%s'", path);
    if (id > 0) return (int)id;
    sql("INSERT INTO folders (parent_id, name, name_fold, path, path_fold, created_at) VALUES (NULL, '%s', lower('%s'), '%s', lower('%s'), '2026-12-16T00:00:00Z')", path, path, path, path);
    return (int)q1("SELECT id FROM folders WHERE path = '%s'", path);
}
/* An imported asset with its inbox copy; returns the id. */
static long long import_asset(const char *folder, const char *name, const char *data, size_t n) {
    char hex[65], ext[16];
    sha_of(data, n, hex);
    st_ext_of(name, ext);
    int fid = folder_id(folder);
    sql("INSERT INTO assets (sha256, size, kind, folder_id, name, name_fold, imported_at, want_path, import_id) "
        "VALUES (x'%s', %zu, 'jpeg', %d, '%s', lower('%s'), '2026-12-16T00:00:00Z', '%s/%s', 'i_00001')", hex, n, fid, name, name, folder, name);
    long long id = q1("SELECT id FROM assets WHERE name = '%s'", name);
    char rel[256];
    sh("mkdir -p '%s/inbox/i_00001'", ROOT);
    snprintf(rel, sizeof rel, "inbox/i_00001/%s.%s", hex, ext);
    writef(rel, data, n);
    pthread_mutex_lock(&A.mu);
    int r = storage_queue_store_locked(&A, id);
    pthread_mutex_unlock(&A.mu);
    CHECK(r == 0, "queue store %lld", id);
    return id;
}
static void run_ops(void) {
    long long id = storage_kick(&A);
    CHECK(id > 0, "kick");
    wait_job(&J, id);
}
static char *readf(const char *rel) {
    char p[8192]; snprintf(p, sizeof p, "%s/%s", ROOT, rel);
    FILE *f = fopen(p, "rb"); if (!f) return NULL;
    char *b = calloc(1, 1 << 20); size_t n = fread(b, 1, (1 << 20) - 1, f); b[n] = 0; fclose(f); return b;
}

static void open_db(void) {
    char p[8192];
    snprintf(p, sizeof p, "%s/state/catalog/okphotos.db", ROOT);
    if (sqlite3_open(p, &A.db) != SQLITE_OK) { fprintf(stderr, "open db\n"); exit(2); }
    sqlite3_exec(A.db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON; PRAGMA busy_timeout=5000;", NULL, NULL, NULL);
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    snprintf(ROOT, sizeof ROOT, "%s", argv[1]);
    const char *migdir = argv[2];
    sh("mkdir -p '%s/state/catalog' '%s/cache' '%s/temp' '%s/originals/w' '%s/originals/p' '%s/export' '%s/inbox' '%s/backup'",
       ROOT, ROOT, ROOT, ROOT, ROOT, ROOT, ROOT, ROOT);
    open_db();
    glob_t g;
    char pat[4096]; snprintf(pat, sizeof pat, "%s/*.sql", migdir);
    if (glob(pat, 0, NULL, &g)) { fprintf(stderr, "no migrations\n"); return 2; }
    sqlite3_exec(A.db, "PRAGMA foreign_keys=OFF; PRAGMA legacy_alter_table=ON;", NULL, NULL, NULL);
    for (size_t i = 0; i < g.gl_pathc; i++) {
        FILE *f = fopen(g.gl_pathv[i], "rb"); char *s = calloc(1, 1 << 20); size_t n = fread(s, 1, (1 << 20) - 1, f); s[n] = 0; fclose(f);
        char *e = NULL;
        if (sqlite3_exec(A.db, s, NULL, NULL, &e) != SQLITE_OK) { fprintf(stderr, "migration %s: %s\n", g.gl_pathv[i], e); return 2; }
        free(s);
    }
    globfree(&g);
    sqlite3_exec(A.db, "PRAGMA legacy_alter_table=OFF; PRAGMA foreign_keys=ON;", NULL, NULL, NULL);
    pthread_mutex_init(&A.mu, NULL);
    pthread_mutex_init(&J.mu, NULL);
    pthread_cond_init(&J.cv, NULL);
    A.root = ROOT;
    A.jobs = &J;

    /* sha256 self-check */
    { char h[65]; sha_of("abc", 3, h); CHECK(!strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "sha256 abc"); }

    /* recovery refuses a non-canonical root */
    { app B = A; char bad[4200]; snprintf(bad, sizeof bad, "%s/../%s", ROOT, strrchr(ROOT, '/') + 1); B.root = bad;
      CHECK(storage_recover(&B) == -1, "non-canonical root refused"); }

    CHECK(storage_recover(&A) == 0, "recover");
    CHECK(call("GET", "/api/other", "", NULL) == -100, "unhandled path");
    CHECK(call("DELETE", "/api/storage/roots", "", NULL) == 405, "405");
    CHECK(call("GET", "/api/storage/roots", "", NULL) == 200 && isnull("library_id") && !strcmp(str("roots.0.state"), "unset")
          && !strcmp(str("roots.3.role"), "previews"), "roots unset: %s", R.body);
    CHECK(call("GET", "/api/storage/roots", "x=1", NULL) == 400 && !strcmp(str("param"), "x"), "unknown query");
    CHECK(call("GET", "/api/storage/plan", "", NULL) == 409 && !strcmp(str("error"), "no_library"), "no_library");
    CHECK(call("GET", "/api/storage/temp", "", NULL) == 200 && !strcmp(str("source"), "default"), "temp: %s", R.body);
    CHECK(call("GET", "/api/storage/cache", "", NULL) == 200 && !strcmp(str("kinds.0.kind"), "thumbs") && num("kinds.4.count") == 0, "cache: %s", R.body);

    /* PUT roots: refusals, then markers */
    char b[16384], w[4200], p[4200], bk[4200];
    snprintf(w, sizeof w, "%s/originals/w", ROOT); snprintf(p, sizeof p, "%s/originals/p", ROOT); snprintf(bk, sizeof bk, "%s/backup", ROOT);
    snprintf(b, sizeof b, "{\"working\":\"/tmp\",\"picked\":\"%s\",\"backup\":\"%s\"}", p, bk);
    CHECK(call("PUT", "/api/storage/roots", "", b) == 400 && !strcmp(str("reason"), "outside_root") && !strcmp(str("param"), "working"), "outside: %s", R.body);
    snprintf(b, sizeof b, "{\"working\":\"%s/../w\",\"picked\":\"%s\",\"backup\":\"%s\"}", p, p, bk);
    CHECK(call("PUT", "/api/storage/roots", "", b) == 400 && !strcmp(str("reason"), "not_absolute"), "dotdot: %s", R.body);
    sh("mkdir -p '%s/outside-target' && ln -s '%s/outside-target' '%s/originals/link'", ROOT, ROOT, ROOT);
    snprintf(b, sizeof b, "{\"working\":\"%s/originals/link\",\"picked\":\"%s\",\"backup\":\"%s\",\"create_markers\":true}", ROOT, p, bk);
    CHECK(call("PUT", "/api/storage/roots", "", b) == 400 && !strcmp(str("param"), "working"), "symlink root refused: %s", R.body);
    CHECK(!exists("outside-target/.okphotos"), "nothing written through the symlink");
    snprintf(b, sizeof b, "{\"working\":\"%s\",\"picked\":\"%s\",\"backup\":\"%s\"}", w, w, bk);
    CHECK(call("PUT", "/api/storage/roots", "", b) == 400 && !strcmp(str("reason"), "overlap"), "overlap: %s", R.body);
    snprintf(b, sizeof b, "{\"working\":\"%s\",\"picked\":\"%s\",\"backup\":\"%s\"}", w, p, bk);
    CHECK(call("PUT", "/api/storage/roots", "", b) == 409 && !strcmp(str("error"), "marker_missing") && path(body(), "roles.2"), "marker_missing: %s", R.body);
    CHECK(!exists("originals/w/.okphotos"), "no marker without confirmation");
    CHECK(q1("SELECT count(*) FROM settings WHERE key = 'library_id'") == 0, "nothing written on 409");
    snprintf(b, sizeof b, "{\"working\":\"%s\",\"picked\":\"%s\",\"backup\":\"%s\",\"previews\":\"okdisk://nas/x\",\"create_markers\":true}", w, p, bk);
    CHECK(call("PUT", "/api/storage/roots", "", b) == 400 && !strcmp(str("reason"), "unsupported"), "previews refused");
    snprintf(b, sizeof b, "{\"working\":\"%s\",\"picked\":\"%s\",\"backup\":\"%s\",\"create_markers\":true}", w, p, bk);
    CHECK(call("PUT", "/api/storage/roots", "", b) == 200 && str("library_id") && !strcmp(str("roots.0.state"), "online")
          && !strcmp(str("roots.1.state"), "online") && !strcmp(str("roots.2.state"), "online") && path(body(), "probe_jobs.2.job_id"), "roots set: %s", R.body);
    wait_all(&J);
    CHECK(exists("originals/w/.okphotos/root.json") && exists("originals/p/.okphotos/root.json") && exists("backup/.okphotos/root.json"), "markers");
    call("GET", "/api/storage/roots", "", NULL);
    CHECK(path(body(), "roots.0.probe.ok") && path(body(), "roots.0.probe.ok")->b == 1, "probe ok: %s", R.body);
    { DIR *d = opendir(w); int probes = 0; struct dirent *e; char od[4300]; snprintf(od, sizeof od, "%s/.okphotos", w); closedir(d);
      d = opendir(od); while ((e = readdir(d))) if (!strncmp(e->d_name, "probe-", 6)) probes++; closedir(d); CHECK(probes == 0, "probe cleaned up"); }
    char *lib = qs("SELECT value FROM settings WHERE key = 'library_id'");
    CHECK(call("PUT", "/api/storage/roots", "", b) == 200, "same roots again");
    { char *lib2 = qs("SELECT value FROM settings WHERE key = 'library_id'"); CHECK(lib && lib2 && !strcmp(lib, lib2), "library id kept"); free(lib2); }
    wait_all(&J);

    /* store: inbox -> working root (STORAGE.md 8.1) */
    long long a1 = import_asset("2026", "A1.JPG", "alpha-bytes-1", 13);
    long long a2 = import_asset("2026", "B2.JPG", "beta-bytes-22", 13);
    long long a3 = import_asset("2026", "C3.JPG", "gamma-bytes-333", 15);
    run_ops();
    CHECK(q1("SELECT count(*) FROM ops WHERE kind = 'store' AND state = 'done'") == 3, "stores done");
    CHECK(exists("originals/w/2026/A1.JPG") && exists("originals/w/2026/C3.JPG"), "stored files");
    CHECK(q1("SELECT count(*) FROM assets WHERE tier = 'working' AND local_state = 'none'") == 3, "tier working, inbox released (cap 0)");
    CHECK(!exists("inbox/i_00001"), "inbox drained");
    { char *c = readf("originals/w/2026/B2.JPG"); CHECK(c && !strcmp(c, "beta-bytes-22"), "bytes"); free(c); }

    /* the sync plan: promote (pick), move (rename), sidecar_put (stars), trash */
    CHECK(call("GET", "/api/storage/plan", "", NULL) == 200 && num("totals.count") == 0 && !strcmp(str("kind"), "sync"), "empty plan: %s", R.body);
    sql("UPDATE assets SET flag = 'pick', want_tier = 'picked', meta_rev = meta_rev + 1 WHERE id = %lld", a1);
    sql("UPDATE assets SET rating = 3, meta_rev = meta_rev + 1 WHERE id = %lld", a2);
    sql("UPDATE assets SET trashed_at = '2026-12-16T00:00:00Z' WHERE id = %lld", a3);
    CHECK(call("GET", "/api/storage/plan", "", NULL) == 200, "plan");
    char pid[64]; snprintf(pid, sizeof pid, "%s", str("plan_id"));
    CHECK(num("groups.0.count") == 1 && num("groups.3.count") == 1 && num("groups.4.count") == 1 && num("groups.1.count") == 0
          && path(body(), "groups.1.held")->b == 1, "groups: %s", R.body);
    CHECK(call("GET", "/api/storage/plan", "", NULL) == 200 && !strcmp(str("plan_id"), pid), "same diff, same id");
    CHECK(call("GET", "/api/storage/plan/items", "plan_id=" "x" "&kind=promote", NULL) == 409 && !strcmp(str("current_plan_id"), pid), "items stale");
    char qq[256]; snprintf(qq, sizeof qq, "plan_id=%s&kind=promote", pid);
    CHECK(call("GET", "/api/storage/plan/items", qq, NULL) == 200 && num("items.0.asset_id") == a1 && !strcmp(str("items.0.dst.root"), "picked"), "items: %s", R.body);
    CHECK(call("POST", "/api/storage/apply", "", "{\"plan_id\":\"p_0000\"}") == 409 && !strcmp(str("error"), "plan_stale"), "apply stale");
    snprintf(b, sizeof b, "{\"plan_id\":\"%s\",\"kinds\":[\"nope\"]}", pid);
    CHECK(call("POST", "/api/storage/apply", "", b) == 400 && !strcmp(str("param"), "kinds"), "bad kinds");
    snprintf(b, sizeof b, "{\"plan_id\":\"%s\",\"kinds\":[\"demote\"]}", pid);
    CHECK(call("POST", "/api/storage/apply", "", b) == 409 && !strcmp(str("error"), "plan_empty"), "plan_empty");
    snprintf(b, sizeof b, "{\"plan_id\":\"%s\"}", pid);
    CHECK(call("POST", "/api/storage/apply", "", b) == 202 && num("batch_id") > 0, "apply: %s", R.body);
    long long batch = num("batch_id"), job = jobnum();
    wait_job(&J, job);
    CHECK(q1("SELECT count(*) FROM ops WHERE batch_id = %lld AND state = 'done'", batch) == 3, "batch done");
    CHECK(exists("originals/p/2026/A1.JPG") && !exists("originals/w/2026/A1.JPG"), "promoted and released");
    CHECK(exists("originals/p/2026/A1.JPG.okp"), "sidecar beside the promoted copy");
    { char *c = readf("originals/w/2026/B2.JPG.okp"); CHECK(c && strstr(c, "\"rating\": 3") && strstr(c, "okphotos-sidecar"), "sidecar_put"); free(c); }
    CHECK(!exists("originals/w/2026/C3.JPG") && q1("SELECT count(*) FROM assets WHERE id = %lld AND stored_path LIKE '.okphotos/trash/%%'", a3) == 1, "trashed");
    CHECK(q1("SELECT count(*) FROM batches WHERE id = %lld AND finished_at IS NOT NULL AND summary LIKE '%%\"done\":3%%'", batch) == 1, "batch summary");
    { ok_job *jj = job_by_id(&J, job); CHECK(jj && strstr(jj->msg, "\"done\":3"), "job result message: %s", jj ? jj->msg : ""); }
    CHECK(call("GET", "/api/storage/plan", "", NULL) == 200 && num("totals.count") == 0, "converged: %s", R.body);

    /* move (rename), then unpick -> held demote */
    sql("UPDATE assets SET name = 'B2-renamed.JPG', name_fold = 'b2-renamed.jpg', want_path = '2026/B2-renamed.JPG' WHERE id = %lld", a2);
    sql("UPDATE assets SET flag = 'none', want_tier = 'working', meta_rev = meta_rev + 1 WHERE id = %lld", a1);
    call("GET", "/api/storage/plan", "", NULL);
    snprintf(pid, sizeof pid, "%s", str("plan_id"));
    CHECK(num("groups.1.count") == 1 && num("groups.2.count") == 1, "demote + move: %s", R.body);
    snprintf(b, sizeof b, "{\"plan_id\":\"%s\",\"kinds\":[\"move\",\"demote\"]}", pid);
    CHECK(call("POST", "/api/storage/apply", "", b) == 202, "apply 2: %s", R.body);
    wait_job(&J, jobnum());
    CHECK(exists("originals/w/2026/B2-renamed.JPG") && exists("originals/w/2026/B2-renamed.JPG.okp") && !exists("originals/w/2026/B2.JPG"), "moved with sidecar");
    CHECK(exists("originals/w/2026/A1.JPG") && !exists("originals/p/2026/A1.JPG") && !exists("originals/p/2026/A1.JPG.okp"), "demoted");
    CHECK(q1("SELECT sidecar_rev_stored = meta_rev FROM assets WHERE id = %lld", a1) == 1, "demote recorded its sidecar revision");

    /* ops listing, retry refusals */
    CHECK(call("GET", "/api/storage/ops", "state=done&limit=2", NULL) == 200 && path(body(), "items.1.id") && str("next") && num("counts.failed") == 0, "ops: %s", R.body);
    CHECK(call("GET", "/api/storage/ops", "state=bogus", NULL) == 400, "ops bad state");
    CHECK(call("POST", "/api/storage/ops/retry", "", "{\"ids\":[999999]}") == 404, "retry unknown");
    CHECK(call("POST", "/api/storage/ops/retry", "", "{\"ids\":[1]}") == 409 && path(body(), "ids.0"), "retry not failed");

    /* a store that finds another file at its destination fails, never overwrites */
    writef("originals/w/2026/D4.JPG", "someone else", 12);
    long long a4 = import_asset("2026", "D4.JPG", "delta-bytes-4", 13);
    run_ops();
    long long fop = q1("SELECT id FROM ops WHERE asset_id = %lld AND kind = 'store'", a4);
    CHECK(q1("SELECT count(*) FROM ops WHERE id = %lld AND state = 'failed' AND last_error LIKE '%%dest_exists%%'", fop) == 1, "dest exists fails");
    { char *c = readf("originals/w/2026/D4.JPG"); CHECK(c && !strcmp(c, "someone else"), "foreign file untouched"); free(c); }
    call("GET", "/api/storage/ops", "state=failed", NULL);
    CHECK(num("counts.failed") == 1 && !strcmp(str("items.0.last_error.error"), "dest_exists"), "failed listed: %s", R.body);
    sh("rm '%s/originals/w/2026/D4.JPG'", ROOT);
    snprintf(b, sizeof b, "{\"ids\":[%lld]}", fop);
    CHECK(call("POST", "/api/storage/ops/retry", "", b) == 200 && num("retried") == 1, "retry");
    wait_all(&J);
    run_ops();
    CHECK(q1("SELECT state = 'done' FROM ops WHERE id = %lld", fop) == 1 && exists("originals/w/2026/D4.JPG"), "retried store done");

    /* symlink planted inside a tier root: the write is refused, nothing lands outside */
    sh("mkdir -p '%s/outside-target2' && ln -s '%s/outside-target2' '%s/originals/w/evil'", ROOT, ROOT, ROOT);
    long long a5 = import_asset("evil", "E5.JPG", "eps-bytes-5", 11);
    run_ops();
    CHECK(q1("SELECT state FROM ops WHERE asset_id = %lld AND kind = 'store'", a5) != -999 &&
          q1("SELECT count(*) FROM ops WHERE asset_id = %lld AND state = 'failed'", a5) == 1, "symlink store failed");
    { DIR *d = opendir(ROOT); (void)d; closedir(d); char od[4300]; snprintf(od, sizeof od, "%s/outside-target2", ROOT);
      DIR *e = opendir(od); int n = 0; struct dirent *de; while ((de = readdir(e))) if (de->d_name[0] != '.') n++; closedir(e);
      CHECK(n == 0, "nothing written outside through a symlink"); }
    sh("rm '%s/originals/w/evil'", ROOT);

    /* crash recovery: an op left running mid-put with a leftover part file */
    long long a6 = import_asset("2026", "F6.JPG", "phi-bytes-66", 12);
    long long op6 = q1("SELECT id FROM ops WHERE asset_id = %lld", a6);
    sql("UPDATE ops SET state = 'running', step = 'put', attempts = 1 WHERE id = %lld", op6);
    { char rel[128]; snprintf(rel, sizeof rel, "originals/w/2026/.F6.JPG.part-%lld", op6); writef(rel, "half", 4); }
    sh("mkdir -p '%s/cache/tmp' && echo x > '%s/cache/tmp/st-leftover' && echo y > '%s/cache/tmp/other-module'", ROOT, ROOT, ROOT);
    CHECK(storage_recover(&A) == 0, "recover 2");
    wait_all(&J);
    CHECK(q1("SELECT state = 'done' FROM ops WHERE id = %lld", op6) == 1, "interrupted op replayed");
    { char rel[128]; snprintf(rel, sizeof rel, "originals/w/2026/.F6.JPG.part-%lld", op6); CHECK(!exists(rel), "part removed by its owner"); }
    CHECK(!exists("cache/tmp/st-leftover") && exists("cache/tmp/other-module"), "only own staging removed");
    /* an inbox asset that lost its store op gets one */
    sql("INSERT INTO assets (sha256, size, kind, folder_id, name, name_fold, imported_at, want_path, import_id) "
        "VALUES (x'%064d', 3, 'jpeg', %d, 'G7.JPG', 'g7.jpg', '2026-12-16T00:00:00Z', '2026/G7.JPG', 'i_00002')", 7, folder_id("2026"));
    CHECK(storage_recover(&A) == 0, "recover 3");
    wait_all(&J);
    CHECK(q1("SELECT count(*) FROM ops o JOIN assets a ON a.id = o.asset_id WHERE a.name = 'G7.JPG' AND o.kind = 'store'") == 1, "store created by recovery");
    sql("DELETE FROM ops WHERE asset_id = (SELECT id FROM assets WHERE name = 'G7.JPG')");
    sql("DELETE FROM assets WHERE name = 'G7.JPG'");

    /* verify: missing, unknown, leftover part, sidecar stale; then the repair plan */
    sh("rm '%s/originals/w/2026/D4.JPG'", ROOT);
    writef("originals/w/2026/stray.JPG", "stray", 5);
    writef("originals/w/2026/.X.JPG.part-99999", "p", 1);
    CHECK(call("POST", "/api/storage/verify", "", "{\"depth\":\"quick\",\"roles\":[\"working\"]}") == 202, "verify: %s", R.body);
    job = jobnum();
    wait_job(&J, job);
    { ok_job *jj = job_by_id(&J, job); const char *m = jj ? strstr(jj->msg, "{") : NULL; sj *v = m ? sj_parse(m, strlen(m)) : NULL;
      CHECK(v && path(v, "findings.missing")->i == 1 && path(v, "findings.unknown")->i == 1 && path(v, "findings.leftover_part")->i == 1
            && path(v, "plan_id")->t == SJ_STR && path(v, "complete")->b, "verify result: %s", jj ? jj->msg : "");
      snprintf(pid, sizeof pid, "%s", v && path(v, "plan_id")->t == SJ_STR ? path(v, "plan_id")->s : ""); sj_free(v); }
    snprintf(qq, sizeof qq, "plan_id=%s", pid);
    CHECK(call("GET", "/api/storage/plan", qq, NULL) == 200 && !strcmp(str("kind"), "repair") && num("groups.2.count") == 1
          && num("groups.1.count") == 1 && num("groups.3.count") == 1 && path(body(), "groups.2.held")->b, "repair plan: %s", R.body);
    snprintf(qq, sizeof qq, "plan_id=%s&kind=forget", pid);
    CHECK(call("GET", "/api/storage/plan/items", qq, NULL) == 200 && !strcmp(str("items.0.finding"), "missing"), "repair items: %s", R.body);
    snprintf(b, sizeof b, "{\"plan_id\":\"%s\",\"kinds\":[\"adopt\"]}", pid);
    CHECK(call("POST", "/api/storage/apply", "", b) == 501 && !strcmp(str("error"), "not_implemented"), "adopt fails closed");
    snprintf(b, sizeof b, "{\"plan_id\":\"%s\",\"kinds\":[\"remove_part\",\"forget\"]}", pid);
    CHECK(call("POST", "/api/storage/apply", "", b) == 202, "repair apply: %s", R.body);
    wait_job(&J, jobnum());
    CHECK(!exists("originals/w/2026/.X.JPG.part-99999") && exists("originals/w/2026/stray.JPG"), "part removed, unknown file kept");
    CHECK(q1("SELECT count(*) FROM assets WHERE id = %lld", a4) == 0, "forgotten");
    CHECK(call("POST", "/api/storage/apply", "", b) == 409 && !strcmp(str("error"), "plan_empty"), "a group is applied once: %s", R.body);

    /* deep verify: a corrupted copy with an intact cached copy -> restore */
    sql("UPDATE assets SET local_state = 'cached' WHERE id = %lld", a2);
    { char *c = qs("SELECT lower(hex(sha256)) FROM assets WHERE id = %lld", a2); char rel[300];
      sh("mkdir -p '%s/cache/originals/%.2s/%.2s'", ROOT, c, c + 2);
      snprintf(rel, sizeof rel, "cache/originals/%.2s/%.2s/%s.jpg", c, c + 2, c); writef(rel, "beta-bytes-22", 13); free(c); }
    writef("originals/w/2026/B2-renamed.JPG", "BETA-BYTES-22", 13);
    sh("rm -f '%s/originals/w/2026/stray.JPG'", ROOT);
    CHECK(call("POST", "/api/storage/verify", "", "{\"depth\":\"deep\",\"roles\":[\"working\"]}") == 202, "deep verify");
    job = jobnum();
    wait_job(&J, job);
    { ok_job *jj = job_by_id(&J, job); const char *m = jj ? strstr(jj->msg, "{") : NULL; sj *v = m ? sj_parse(m, strlen(m)) : NULL;
      CHECK(v && path(v, "findings.hash_mismatch")->i == 1 && path(v, "bytes_hashed")->i > 0, "deep: %s", jj ? jj->msg : "");
      snprintf(pid, sizeof pid, "%s", v && path(v, "plan_id")->t == SJ_STR ? path(v, "plan_id")->s : ""); sj_free(v); }
    snprintf(b, sizeof b, "{\"plan_id\":\"%s\",\"kinds\":[\"restore\"]}", pid);
    CHECK(call("POST", "/api/storage/apply", "", b) == 202, "restore: %s", R.body);
    wait_job(&J, jobnum());
    { char *c = readf("originals/w/2026/B2-renamed.JPG"); CHECK(c && !strcmp(c, "beta-bytes-22"), "restored bytes"); free(c); }
    CHECK(q1("SELECT count(*) FROM ops WHERE kind = 'restore' AND state = 'done'") == 1, "restore done");

    /* empty trash */
    CHECK(call("POST", "/api/storage/trash/empty", "", "{}") == 400 && !strcmp(str("param"), "confirm"), "confirm required");
    CHECK(call("POST", "/api/storage/trash/empty", "", "{\"confirm\":true}") == 202, "empty trash");
    job = jobnum();
    wait_job(&J, job);
    CHECK(q1("SELECT count(*) FROM assets WHERE id = %lld", a3) == 0, "trashed asset deleted");
    { ok_job *jj = job_by_id(&J, job); CHECK(jj && strstr(jj->msg, "\"assets\":1"), "trash result: %s", jj ? jj->msg : ""); }

    /* cache evict */
    sh("mkdir -p '%s/cache/previews/aa/bb'", ROOT);
    writef("cache/previews/aa/bb/aabb0000000000000000000000000000000000000000000000000000000000000-0.jpg", "0123456789", 10);
    CHECK(call("POST", "/api/storage/cache/evict", "", "{\"kinds\":[\"thumbs\"]}") == 400, "thumbs never evicted");
    CHECK(call("POST", "/api/storage/cache/evict", "", "{\"kinds\":[\"previews\",\"originals\"]}") == 200 && num("by_kind.previews") == 10
          && num("by_kind.originals") == 13, "evict: %s", R.body);
    CHECK(q1("SELECT local_state FROM assets WHERE id = %lld", a2) == 0 && 1, "evict");
    { char *ls = qs("SELECT local_state FROM assets WHERE id = %lld", a2); CHECK(ls && !strcmp(ls, "none"), "evicted original -> local none"); free(ls); }

    /* temp */
    snprintf(b, sizeof b, "{\"path\":\"/tmp\"}");
    CHECK(call("PUT", "/api/storage/temp", "", b) == 400 && !strcmp(str("param"), "path"), "temp outside refused");
    sh("mkdir -p '%s/temp/sub'", ROOT);
    snprintf(b, sizeof b, "{\"path\":\"%s/temp/sub\"}", ROOT);
    CHECK(call("PUT", "/api/storage/temp", "", b) == 200 && !strcmp(str("source"), "config") && path(body(), "writable")->b, "temp set: %s", R.body);
    CHECK(call("PUT", "/api/storage/temp", "", "{\"path\":null}") == 200 && !strcmp(str("source"), "default"), "temp reset");

    /* previews and rebuild fail closed or are the documented no-op */
    CHECK(call("POST", "/api/storage/previews/warm", "", "{\"ids\":[1,2]}") == 200, "warm no-op");
    CHECK(call("POST", "/api/storage/previews/build", "", "{}") == 503 && !strcmp(str("root"), "previews"), "build offline");
    CHECK(call("POST", "/api/storage/rebuild", "", "{}") == 501, "rebuild not implemented");
    CHECK(call("POST", "/api/storage/rebuild/install", "", "{}") == 501, "install not implemented");
    CHECK(call("POST", "/api/storage/apply", "", "not json") == 400 && !strcmp(str("error"), "invalid_json"), "invalid json");

    /* offline root: plan items blocked, apply records blocked, nothing written */
    sh("mv '%s/originals/p/.okphotos/root.json' '%s/originals/p/.okphotos/root.json.off'", ROOT, ROOT);
    sql("UPDATE assets SET flag = 'pick', want_tier = 'picked', meta_rev = meta_rev + 1 WHERE id = %lld", a1);
    call("GET", "/api/storage/plan", "", NULL);
    snprintf(pid, sizeof pid, "%s", str("plan_id"));
    CHECK(!strcmp(str("roots.1.state"), "offline") && num("groups.0.blocked") == 1, "blocked in plan: %s", R.body);
    snprintf(b, sizeof b, "{\"plan_id\":\"%s\"}", pid);
    CHECK(call("POST", "/api/storage/apply", "", b) == 202, "apply blocked");
    wait_all(&J);
    CHECK(q1("SELECT count(*) FROM ops WHERE kind = 'promote' AND state = 'blocked'") == 1 && !exists("originals/p/2026/A1.JPG"), "blocked, nothing written");
    CHECK(call("POST", "/api/storage/verify", "", "{\"roles\":[\"picked\"]}") == 503 && !strcmp(str("root"), "picked"), "verify offline");
    sh("mv '%s/originals/p/.okphotos/root.json.off' '%s/originals/p/.okphotos/root.json'", ROOT, ROOT);
    CHECK(call("GET", "/api/storage/ops", "", NULL) == 200, "ops kicks blocked");
    wait_all(&J);
    CHECK(exists("originals/p/2026/A1.JPG") && q1("SELECT state = 'done' FROM ops WHERE kind = 'promote' ORDER BY id DESC LIMIT 1") == 1, "resumed when back");

    /* job_running */
    J.refuse = 0;
    CHECK(q1("SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying','blocked')") == 0, "no live ops at end");
    wait_all(&J);
    sj_free(J_);
    free(R.body);
    free(lib);
    sqlite3_close(A.db);
    printf("storage unit: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
EOF

SRC="native/storage.c native/st_util.c native/st_fs.c native/st_ops.c native/st_verify.c native/st_roots.c native/st_cache.c"
SAN=${SANITIZE:-address,undefined}   # SANITIZE=thread for a TSan run
FLAGS="-std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -Wall -Wextra -Wshadow -Wno-unused-parameter -fsanitize=$SAN -fno-omit-frame-pointer"
# shellcheck disable=SC2086
for f in $SRC; do $CC $FLAGS -Werror -I"$T/include" -Inative -c "$f" -o "$T/w.o" 2>"$T/warn.log" || { cat "$T/warn.log"; exit 1; }; done
# shellcheck disable=SC2086
$CC $FLAGS -I"$T/include" -Inative -o "$T/harness" "$T/harness.c" $SRC -lsqlite3 -pthread
ROOTDIR=$(mktemp -d "${TMPDIR:-/tmp}/okp-native-storage.XXXXXX")
ROOTDIR=$(cd "$ROOTDIR" && pwd -P)
trap 'rm -rf "$ROOTDIR"' EXIT INT TERM
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 TSAN_OPTIONS=halt_on_error=1 \
  "$T/harness" "$ROOTDIR/root" "$here/internal/catalog/migrations"

# ---- HTTP mode ------------------------------------------------------------------------------
if [ -z "${BIN:-}" ]; then
  echo "storage http: skipped (set BIN to the native daemon to run it)"
  exit 0
fi
command -v curl >/dev/null || { echo "storage http: curl missing" >&2; exit 1; }
HR="$ROOTDIR/http-root"
if make -n native-init ROOT="$HR" >/dev/null 2>&1; then
  make --no-print-directory native-init ROOT="$HR" >/dev/null
else
  echo "storage http: no native-init target; making the root by hand" >&2
  mkdir -p "$HR/state/catalog" "$HR/cache" "$HR/temp" "$HR/originals" "$HR/export" "$HR/inbox" "$HR/backup"
fi
mkdir -p "$HR/originals/w" "$HR/originals/p" "$HR/backup"
out="$ROOTDIR/http.out"
"$BIN" --root "$HR" --port 0 >"$out" 2>"$ROOTDIR/http.err" &
pid=$!
trap 'kill "$pid" 2>/dev/null; rm -rf "$ROOTDIR"' EXIT INT TERM
i=0
while [ ! -s "$out" ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
URL=$(head -n 1 "$out")
case "$URL" in http://127.0.0.1:*) ;; *) echo "storage http: no URL from $BIN" >&2; cat "$ROOTDIR/http.err" >&2; exit 1 ;; esac
URL=${URL%/}
H="X-OKPhotos: 1"
fail=0
expect() { # status method path [body]
  want=$1; m=$2; p=$3; shift 3
  if [ $# -gt 0 ]; then
    got=$(curl -s -o "$ROOTDIR/b" -w '%{http_code}' -X "$m" -H "$H" -H 'Content-Type: application/json' --data-binary "$1" "$URL$p")
  else
    got=$(curl -s -o "$ROOTDIR/b" -w '%{http_code}' -X "$m" -H "$H" "$URL$p")
  fi
  if [ "$got" != "$want" ]; then echo "FAIL $m $p: $got (want $want): $(cat "$ROOTDIR/b")" >&2; fail=1; fi
}
expect 200 GET /api/storage/roots
expect 200 GET /api/storage/temp
expect 200 GET /api/storage/cache
expect 400 PUT /api/storage/roots '{"working":"/tmp","picked":"/tmp/x","backup":"/tmp/y"}'
expect 409 PUT /api/storage/roots "{\"working\":\"$HR/originals/w\",\"picked\":\"$HR/originals/p\",\"backup\":\"$HR/backup\"}"
expect 200 PUT /api/storage/roots "{\"working\":\"$HR/originals/w\",\"picked\":\"$HR/originals/p\",\"backup\":\"$HR/backup\",\"create_markers\":true}"
expect 200 GET /api/storage/plan
expect 200 GET /api/storage/ops
expect 501 POST /api/storage/rebuild '{}'
[ -f "$HR/originals/w/.okphotos/root.json" ] || { echo "FAIL: no marker over HTTP" >&2; fail=1; }
kill "$pid"
[ $fail -eq 0 ] && echo "storage http: ok"
exit $fail
