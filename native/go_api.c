/* go_api.c - the roots and settings endpoints of a served Go library (native/EXISTING.md
 * "Roots and settings"): GET/PUT /api/settings, GET/PUT /api/storage/roots and
 * POST /api/storage/roots/probe with config.json as the authority (go_config.h), as
 * internal/server/storageapi (settings.go, roots.go) answers them for an existing library.
 * main.c asks this file first, in a Go layout only; a native root never reaches it.
 */
#include "app.h"
#include "go_config.h"
#include "go_setup.h"
#include "st_fs.h"

#include "plat.h"
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- small helpers ------------------------------------------------------------------------- */

typedef struct jb {
    char *p;
    size_t n, cap;
    int oom;
} jb;

static void jb_put(jb *b, const char *s, size_t n)
{
    if (b->oom) return;
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 2048;
        while (c < b->n + n + 1) c *= 2;
        char *q = realloc(b->p, c);
        if (!q) {
            b->oom = 1;
            return;
        }
        b->p = q;
        b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}
static void jb_s(jb *b, const char *s) { jb_put(b, s, strlen(s)); }
static void jb_f(jb *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n >= 0 && (size_t)n < sizeof tmp) jb_put(b, tmp, (size_t)n);
    else b->oom = 1;
}
static void jb_q(jb *b, const char *s)
{
    char *q = app_json_str(s);
    if (!q) {
        jb_s(b, "null");
        return;
    }
    jb_s(b, q);
    free(q);
}

static int send_jb(ok_response *res, int status, jb *b)
{
    if (b->oom || !b->p) {
        free(b->p);
        return -1;
    }
    int rc = app_json(res, status, b->p);
    free(b->p);
    return rc;
}

static void utc(time_t t, char out[32])
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static sqlite3 *mem_db(void)
{
    sqlite3 *m = NULL;
    if (sqlite3_open_v2(":memory:", &m, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK) {
        sqlite3_close(m);
        return NULL;
    }
    return m;
}

/* One text column of sql with up to two text arguments; *out malloc'd (NULL for SQL NULL). */
static int q_text(sqlite3 *m, const char *sql, const char *p1, const char *p2, char **out)
{
    sqlite3_stmt *st = NULL;
    *out = NULL;
    if (sqlite3_prepare_v2(m, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    if (p1) sqlite3_bind_text(st, 1, p1, -1, SQLITE_STATIC);
    if (p2) sqlite3_bind_text(st, 2, p2, -1, SQLITE_STATIC);
    int rc = -1, s = sqlite3_step(st);
    if (s == SQLITE_ROW) {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        rc = 0;
        if (t && strlen(t) != (size_t)sqlite3_column_bytes(st, 0)) rc = -2; /* an escaped NUL: refused, not cut */
        else if (t && !(*out = strdup(t))) rc = -1;
    } else if (s == SQLITE_DONE) {
        rc = 0;
    }
    sqlite3_finalize(st);
    return rc;
}

static int bad_request(ok_response *res, const char *param, const char *msg)
{
    return app_error_param(res, 400, "bad_request", msg, param);
}

static int check_no_query(const ok_request *req, ok_response *res)
{
    const char *q = ok_req_query(req);
    if (q && q[0]) {
        bad_request(res, "query", "this endpoint takes no query parameters");
        return 1;
    }
    return 0;
}

/* ---- settings (docs/API.md 10, storageapi/settings.go) ------------------------------------ */

static int h_settings_get(app *a, ok_response *res)
{
    go_file f;
    go_store_get(a->go, &f);
    char *js = go_settings_json(&f.s);
    if (!js) return -1;
    int rc = app_json(res, 200, js);
    free(js);
    return rc;
}

typedef struct set_arg {
    const go_file *next;
} set_arg;

static int apply_settings(go_file *f, void *arg)
{
    f->s = ((set_arg *)arg)->next->s;
    return 0;
}

static int h_settings_put(app *a, const ok_request *req, ok_response *res)
{
    char *body = NULL;
    if (app_body(req, &body, 64 << 10) != 0) return app_body_error(res, errno);
    sqlite3 *m = mem_db();
    go_file *f = malloc(sizeof *f), *next = malloc(sizeof *next);
    char *base = NULL, *merged = NULL, *file = NULL, *cand = NULL;
    char param[96], err[600];
    int rc = -1;
    if (!m || !f || !next) goto out;
    go_store_get(a->go, f);
    if (!(base = go_settings_json(&f->s))) goto out;
    /* storageapi mergeInto: every key of the patch must exist; objects only replace objects. */
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(m, "SELECT p.fullkey, p.type, json_type(?2, p.fullkey) FROM json_tree(?1) p WHERE p.fullkey <> '$'"
                              " ORDER BY p.id", -1, &st, NULL) != SQLITE_OK)
        goto out;
    sqlite3_bind_text(st, 1, body, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, base, -1, SQLITE_STATIC);
    char name[160] = "", why[200] = "";
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *k = (const char *)sqlite3_column_text(st, 0), *pt = (const char *)sqlite3_column_text(st, 1),
                   *bt = (const char *)sqlite3_column_text(st, 2);
        size_t o = 0;
        for (const char *c = k + 2; *c && o + 1 < sizeof name; c++)
            if (*c != '"') name[o++] = *c;
        name[o] = '\0';
        if (!bt) snprintf(why, sizeof why, "unknown setting \"%s\"", name);
        else if (strcmp(bt, "object") == 0 && strcmp(pt, "object") != 0) snprintf(why, sizeof why, "%s must be an object", name);
        else if (strcmp(bt, "object") != 0 && strcmp(pt, "object") == 0) snprintf(why, sizeof why, "%s has the wrong type", name);
        if (why[0]) break;
    }
    sqlite3_finalize(st);
    if (why[0]) {
        rc = bad_request(res, name, why);
        goto out;
    }
    /* json_patch drops members set to null; interval_minutes keeps an explicit null. */
    if (q_text(m,
               "SELECT CASE WHEN json_type(?2, '$.backup.schedule.interval_minutes') = 'null'"
               " THEN json_set(p, '$.backup.schedule.interval_minutes', json('null')) ELSE p END"
               " FROM (SELECT json_patch(?1, ?2) AS p)",
               base, body, &merged) != 0 || !merged)
        goto out;
    if (!(file = go_file_marshal(f))) goto out;
    if (q_text(m, "SELECT json_set(?1, '$.settings', json(?2))", file, merged, &cand) != 0 || !cand) goto out;
    if (go_config_validate(go_store_layout(a->go), cand, param, sizeof param, err, sizeof err) != 0) {
        const char *p = strncmp(param, "settings.", 9) == 0 ? param + 9 : param[0] ? param : "settings";
        char msg[640];
        const char *colon = strstr(err, ": settings.");
        snprintf(msg, sizeof msg, "%s", colon ? colon + 11 : err);
        rc = bad_request(res, p, msg);
        goto out;
    }
    if (go_file_parse(cand, next) != 0) goto out;
    set_arg sa = {next};
    int u = go_store_update(a->go, apply_settings, &sa, a->db, &a->mu, param, sizeof param, err, sizeof err);
    if (u == 1) {
        rc = bad_request(res, param[0] ? param : "settings", err);
    } else if (u != 0) {
        fprintf(stderr, "okphotos-native: PUT /api/settings: %s\n", err);
        rc = -1;
    } else {
        app_jobs_publish(a->jobs, "settings", "{}");
        rc = h_settings_get(a, res);
    }
out:
    free(body);
    free(base);
    free(merged);
    free(file);
    free(cand);
    free(f);
    free(next);
    sqlite3_close(m);
    return rc;
}

/* ---- roots (docs/API.md 8.1, storageapi/roots.go) ----------------------------------------- */

static pthread_mutex_t probe_mu = PTHREAD_MUTEX_INITIALIZER;
static char *probe_last[GO_ROLES]; /* last probe result JSON per role (with its "path") */
static char probe_path[GO_ROLES][PATH_MAX];
static long long probe_job[GO_ROLES]; /* running probe job, else 0 */

static void tier_counts(app *a, long long cnt[2], long long bytes[2])
{
    cnt[0] = cnt[1] = bytes[0] = bytes[1] = 0;
    if (app_go_no_library()) return; /* no catalog yet: nothing is stored */
    sqlite3_stmt *s = NULL;
    pthread_mutex_lock(&a->mu);
    if (sqlite3_prepare_v2(a->db, "SELECT tier, count(*), ifnull(sum(size), 0) FROM assets WHERE tier IN ('working', 'picked')"
                                  " GROUP BY tier", -1, &s, NULL) == SQLITE_OK) {
        while (sqlite3_step(s) == SQLITE_ROW) {
            int i = strcmp((const char *)sqlite3_column_text(s, 0), "picked") == 0;
            cnt[i] = sqlite3_column_int64(s, 1);
            bytes[i] = sqlite3_column_int64(s, 2);
        }
    }
    sqlite3_finalize(s);
    pthread_mutex_unlock(&a->mu);
}

static void root_json(app *a, jb *b, int role, const go_root_view *v, long long assets, long long bytes, long long transfers)
{
    static const char *const names[] = {"unset", "online", "offline", "foreign"};
    char since[32];
    utc(a->started_at, since);
    jb_s(b, "{\"role\":");
    jb_q(b, go_role_names[role]);
    jb_s(b, ",\"path\":");
    if (v->state == GO_RV_UNSET) jb_s(b, "null");
    else jb_q(b, v->path);
    jb_f(b, ",\"state\":\"%s\",\"since\":\"%s\",\"error\":", names[v->state], since);
    if (v->state != GO_RV_UNSET && v->state != GO_RV_ONLINE && v->why[0]) jb_q(b, v->why);
    else jb_s(b, "null");
    jb_s(b, ",\"marker\":");
    if (v->marker.valid) {
        jb_s(b, "{\"library_id\":");
        jb_q(b, v->marker.library_id);
        jb_s(b, ",\"role\":");
        jb_q(b, v->marker.role);
        jb_s(b, ",\"created_at\":");
        jb_q(b, v->marker.created_at);
        jb_s(b, "}");
    } else {
        jb_s(b, "null");
    }
    jb_f(b, ",\"assets\":%lld,\"bytes\":%lld,\"free_bytes_hint\":", v->state == GO_RV_UNSET ? 0 : assets,
         v->state == GO_RV_UNSET ? 0 : bytes);
    if (v->free_bytes >= 0) jb_f(b, "%lld", v->free_bytes);
    else jb_s(b, "null");
    jb_f(b, ",\"transfers\":%lld,\"probe\":", transfers);
    pthread_mutex_lock(&probe_mu);
    if (probe_last[role] && v->state != GO_RV_UNSET && strcmp(probe_path[role], v->path) == 0) jb_s(b, probe_last[role]);
    else jb_s(b, "null");
    pthread_mutex_unlock(&probe_mu);
    jb_s(b, "}");
}

/* The members of the GET body without the closing brace. */
static void roots_body(app *a, jb *b)
{
    long long cnt[2], bytes[2];
    tier_counts(a, cnt, bytes);
    go_file f;
    go_store_get(a->go, &f);
    jb_s(b, "{\"library_id\":");
    if (app_go_no_library()) jb_s(b, "null");
    else jb_q(b, a->library_id);
    jb_s(b, ",\"roots\":[");
    for (int r = 0; r < GO_ROLES; r++) {
        go_root_view v;
        go_root_check(a->go, r, f.root_set[r] ? f.root[r] : "", &v);
        if (r) jb_s(b, ",");
        root_json(a, b, r, &v, r < 2 ? cnt[r] : 0, r < 2 ? bytes[r] : 0, f.s.transfers_per_root);
    }
    jb_s(b, "]");
}

static int h_roots_get(app *a, ok_response *res)
{
    jb b = {0};
    roots_body(a, &b);
    jb_s(&b, "}");
    return send_jb(res, 200, &b);
}

/* ---- probe (STORAGE.md 5.3, fsx.Probe; a lighter "large" file, see EXISTING.md) ----------- */

#define PROBE_SMALL 4096
#define PROBE_LARGE (4 << 20)

typedef struct probe_arg {
    app *a;
    int role;
    char path[PATH_MAX];
} probe_arg;

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void fill(unsigned char *p, size_t n, unsigned seed)
{
    unsigned long long x = seed * 2654435761ULL | 1;
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        p[i] = (unsigned char)x;
    }
}

typedef struct pstep {
    const char *name;
    int ran, ok;
    long long ms, bytes;
    char err[160];
} pstep;

static int probe_fn(ok_job *job, void *arg)
{
    probe_arg *pa = arg;
    app *a = pa->a;
    go_root_view v;
    go_root_check(a->go, pa->role, pa->path, &v);
    pstep steps[] = {{"mkdir", 0, 0, 0, -1, ""},       {"put_small", 0, 0, 0, -1, ""}, {"put_large", 0, 0, 0, PROBE_LARGE, ""},
                     {"fetch_small", 0, 0, 0, -1, ""}, {"fetch_large", 0, 0, 0, PROBE_LARGE, ""},
                     {"rename", 0, 0, 0, -1, ""},      {"remove", 0, 0, 0, -1, ""},    {"free_space", 0, 0, 0, -1, ""}};
    enum { NSTEPS = sizeof steps / sizeof steps[0] };
    unsigned char *small = malloc(PROBE_SMALL), *large = malloc(PROBE_LARGE);
    char rnd[17], dir[64], fs[96], fl[96], fm[96];
    unsigned seed = (unsigned)time(NULL) ^ (unsigned)getpid();
    snprintf(rnd, sizeof rnd, "%08x%08x", seed, (unsigned)now_ms());
    snprintf(dir, sizeof dir, ".okphotos/probe-%s", rnd);
    snprintf(fs, sizeof fs, "%s/small", dir);
    snprintf(fl, sizeof fl, "%s/large", dir);
    snprintf(fm, sizeof fm, "%s/small-renamed", dir);
    int failed = v.state != GO_RV_ONLINE || !small || !large;
    long long freeb = -1;
    double wmbps = -1, rmbps = -1;
    int dfd = -1;
    od_client *c = NULL;
    char err[160] = "";
    if (!failed && !v.okdisk && (dfd = st_open_abs_dir(v.real)) < 0) failed = 1;
    if (!failed && v.okdisk && !(c = go_store_okdisk(a->go, pa->path, pa->role, err, sizeof err))) failed = 1;
    if (small) fill(small, PROBE_SMALL, 42);
    if (large) fill(large, PROBE_LARGE, seed);
    uint8_t want_s[32], want_l[32];
    if (small) od_sha256(small, PROBE_SMALL, want_s);
    if (large) od_sha256(large, PROBE_LARGE, want_l);
    for (int i = 0; i < NSTEPS && !failed; i++) {
        if (ok_job_cancelled(job)) {
            failed = 1;
            break;
        }
        pstep *p = &steps[i];
        long long t0 = now_ms();
        int e = 0;
        od_err oe = OD_OK;
        uint8_t got[32];
        int64_t n = 0;
        if (!v.okdisk) {
            char tag[20];
            snprintf(tag, sizeof tag, "x%.8s", rnd);
            switch (i) {
            case 0: e = st_mkdirall(dfd, dir); break;
            case 1: e = st_put_mem(dfd, fs, small, PROBE_SMALL, tag); break;
            case 2: e = st_put_mem(dfd, fl, large, PROBE_LARGE, tag); break;
            case 3:
                e = st_fetch(dfd, fs, got, &n, NULL, NULL);
                if (!e && (n != PROBE_SMALL || memcmp(got, want_s, 32))) e = ST_E_HASH;
                break;
            case 4:
                e = st_fetch(dfd, fl, got, &n, NULL, NULL);
                if (!e && (n != PROBE_LARGE || memcmp(got, want_l, 32))) e = ST_E_HASH;
                break;
            case 5: e = st_rename(dfd, fs, fm); break;
            case 6:
                e = st_remove(dfd, fm);
                if (!e) e = st_remove(dfd, fl);
                if (!e) e = st_rmdir_empty(dfd, dir);
                break;
            case 7: {
                int64_t fb = -1;
                e = st_free_space(dfd, &fb, NULL);
                freeb = fb;
                break;
            }
            }
            if (e) snprintf(p->err, sizeof p->err, "%s", st_strerror(e));
        } else {
            void *data = NULL;
            size_t len = 0;
            switch (i) {
            case 0: oe = od_mkdir(c, dir); break;
            case 1: oe = od_put_mem(c, fs, small, PROBE_SMALL); break;
            case 2: oe = od_put_mem(c, fl, large, PROBE_LARGE); break;
            case 3:
                oe = od_get_mem(c, fs, PROBE_SMALL, &data, &len, got);
                if (oe == OD_OK && (len != PROBE_SMALL || memcmp(got, want_s, 32))) oe = OD_EMISMATCH;
                break;
            case 4:
                oe = od_get_mem(c, fl, PROBE_LARGE, &data, &len, got);
                if (oe == OD_OK && (len != PROBE_LARGE || memcmp(got, want_l, 32))) oe = OD_EMISMATCH;
                break;
            case 5: oe = od_rename(c, fs, fm); break;
            case 6:
                oe = od_remove(c, fm);
                if (oe == OD_OK) oe = od_remove(c, fl);
                if (oe == OD_OK) oe = od_rmdir(c, dir);
                break;
            case 7: oe = OD_EINVAL; snprintf(p->err, sizeof p->err, "not reported by OKDisk"); break;
            }
            free(data);
            e = oe != OD_OK;
            if (e && !p->err[0]) snprintf(p->err, sizeof p->err, "%s", od_strerror(oe));
        }
        p->ran = 1;
        p->ms = now_ms() - t0;
        p->ok = !e;
        if (i == 2 && !e) wmbps = p->ms > 0 ? PROBE_LARGE / 1e6 / (p->ms / 1000.0) : 0;
        if (i == 4 && !e) rmbps = p->ms > 0 ? PROBE_LARGE / 1e6 / (p->ms / 1000.0) : 0;
        if (e && i != 7) failed = 1;
    }
    if (failed && v.state == GO_RV_ONLINE) { /* best effort: leave nothing behind */
        if (dfd >= 0) {
            st_remove(dfd, fs);
            st_remove(dfd, fm);
            st_remove(dfd, fl);
            st_rmdir_empty(dfd, dir);
        } else if (c) {
            od_remove(c, fs);
            od_remove(c, fm);
            od_remove(c, fl);
            od_rmdir(c, dir);
        }
    }
    if (dfd >= 0) close(dfd);
    if (c) od_close(c);
    free(small);
    free(large);
    char at[32];
    utc(time(NULL), at);
    jb b = {0};
    jb_s(&b, "{\"path\":");
    jb_q(&b, pa->path);
    jb_s(&b, ",\"role\":");
    jb_q(&b, go_role_names[pa->role]);
    jb_f(&b, ",\"at\":\"%s\",\"ok\":%s,\"steps\":[", at, failed ? "false" : "true");
    for (int i = 0, n = 0; i < NSTEPS; i++) {
        if (!steps[i].ran) continue;
        jb_f(&b, "%s{\"name\":\"%s\",\"ok\":%s,\"ms\":%lld,\"error\":", n++ ? "," : "", steps[i].name, steps[i].ok ? "true" : "false",
             steps[i].ms);
        if (steps[i].ok) jb_s(&b, "null");
        else jb_q(&b, steps[i].err);
        if (steps[i].bytes >= 0) jb_f(&b, ",\"bytes\":%lld", steps[i].bytes);
        jb_s(&b, "}");
    }
    jb_s(&b, "],\"write_mbps\":");
    if (wmbps >= 0) jb_f(&b, "%.1f", wmbps);
    else jb_s(&b, "null");
    jb_s(&b, ",\"read_mbps\":");
    if (rmbps >= 0) jb_f(&b, "%.1f", rmbps);
    else jb_s(&b, "null");
    jb_s(&b, ",\"free_bytes_hint\":");
    if (freeb >= 0) jb_f(&b, "%lld}", freeb);
    else jb_s(&b, "null}");
    pthread_mutex_lock(&probe_mu);
    if (!b.oom) {
        free(probe_last[pa->role]);
        probe_last[pa->role] = b.p;
        b.p = NULL;
        snprintf(probe_path[pa->role], sizeof probe_path[pa->role], "%s", pa->path);
    }
    probe_job[pa->role] = 0;
    pthread_mutex_unlock(&probe_mu);
    free(b.p);
    ok_job_progress(job, 1, 1, failed ? "probe failed" : "probe ok");
    return failed ? -1 : 0;
}

static void probe_destroy(void *arg) { free(arg); }

/* Starts a probe of role at path: the job id, 0 when one runs (*busy), -1. */
static long long start_probe(app *a, int role, const char *path, long long *busy)
{
    pthread_mutex_lock(&probe_mu);
    if (probe_job[role]) {
        *busy = probe_job[role];
        pthread_mutex_unlock(&probe_mu);
        return 0;
    }
    probe_job[role] = -1; /* reserved */
    pthread_mutex_unlock(&probe_mu);
    probe_arg *pa = calloc(1, sizeof *pa);
    long long id = -1;
    if (pa) {
        pa->a = a;
        pa->role = role;
        snprintf(pa->path, sizeof pa->path, "%s", path);
        id = app_jobs_submit(a->jobs, "storage_probe", probe_fn, pa, probe_destroy);
        if (id <= 0) free(pa);
    }
    pthread_mutex_lock(&probe_mu);
    if (probe_job[role] == -1) probe_job[role] = id > 0 ? id : 0;
    pthread_mutex_unlock(&probe_mu);
    return id > 0 ? id : -1;
}

static int h_probe(app *a, const ok_request *req, ok_response *res)
{
    char *body = NULL, *role = NULL, *extra = NULL;
    if (app_body(req, &body, 4096) != 0) return app_body_error(res, errno);
    sqlite3 *m = mem_db();
    int rc = -1;
    if (!m) goto out;
    int qk = q_text(m, "SELECT key FROM json_each(?1) WHERE key <> 'role' LIMIT 1", body, NULL, &extra);
    if (qk == -2) {
        rc = bad_request(res, "", "unknown field");
        goto out;
    }
    if (qk != 0) goto out;
    if (extra) {
        rc = bad_request(res, extra, "unknown field");
        goto out;
    }
    int qr = q_text(m, "SELECT CASE WHEN json_type(?1, '$.role') = 'text' THEN json_extract(?1, '$.role') END", body, NULL, &role);
    if (qr != 0 && qr != -2) goto out; /* -2 (a NUL in role): role stays NULL, refused below */
    int r = go_role_index(role);
    if (r < 0) {
        rc = bad_request(res, "role", "role must be working, picked, backup or previews");
        goto out;
    }
    go_root_view v;
    go_store_root(a->go, r, &v);
    if (v.state != GO_RV_ONLINE) {
        char msg[400];
        snprintf(msg, sizeof msg, "the %s root is not online%s%s", go_role_names[r], v.why[0] ? ": " : "", v.why);
        char *q = app_json_str(msg);
        jb b = {0};
        jb_f(&b, "{\"error\":\"root_offline\",\"message\":%s,\"root\":\"%s\"}", q ? q : "\"\"", go_role_names[r]);
        free(q);
        rc = send_jb(res, 503, &b);
        goto out;
    }
    long long busy = 0, id = start_probe(a, r, v.path, &busy);
    char o[96];
    if (id == 0) {
        snprintf(o, sizeof o, "{\"error\":\"job_running\",\"message\":\"a probe of this root is already running\",\"job_id\":\"j_%05lld\"}",
                 busy);
        rc = app_json(res, 409, o);
    } else if (id > 0) {
        snprintf(o, sizeof o, "{\"job_id\":\"j_%05lld\"}", id);
        rc = app_json(res, 202, o);
    }
out:
    free(body);
    free(role);
    free(extra);
    sqlite3_close(m);
    return rc;
}

/* ---- PUT /api/storage/roots ---------------------------------------------------------------- */

static int root_invalid(ok_response *res, const char *role, const char *reason, const char *msg)
{
    char *q = app_json_str(msg);
    jb b = {0};
    jb_f(&b, "{\"error\":\"root_invalid\",\"message\":%s,\"param\":\"%s\",\"reason\":\"%s\"}", q ? q : "\"\"", role, reason);
    free(q);
    return send_jb(res, 400, &b);
}

static int roles_conflict(ok_response *res, const char *code, const char *msg, const int *flag)
{
    jb b = {0};
    jb_f(&b, "{\"error\":\"%s\",\"message\":\"%s\",\"roles\":[", code, msg);
    for (int r = 0, n = 0; r < GO_ROLES; r++)
        if (flag[r]) jb_f(&b, "%s\"%s\"", n++ ? "," : "", go_role_names[r]);
    jb_s(&b, "]}");
    return send_jb(res, 409, &b);
}

typedef struct roots_arg {
    char (*want)[PATH_MAX];
    int new_library; /* docs/API.md 10: the originals cap is fixed when the library is created */
} roots_arg;

static int apply_roots(go_file *f, void *arg)
{
    roots_arg *ra = arg;
    for (int r = 0; r < GO_ROLES; r++) {
        f->root_set[r] = ra->want[r][0] != '\0';
        snprintf(f->root[r], sizeof f->root[r], "%s", ra->want[r]);
    }
    if (ra->new_library) f->s.originals_cap = 0; /* config.OriginalsCapFor: on-demand only */
    return 0;
}

static int clean_abs(const char *p) { return p[0] == '/' && (p[1] == '\0' || st_rel_ok(p + 1, 1)); }

static int h_roots_put(app *a, const ok_request *req, ok_response *res)
{
    char *body = NULL, *extra = NULL;
    if (app_body(req, &body, 64 << 10) != 0) return app_body_error(res, errno);
    sqlite3 *m = mem_db();
    go_file *cur = malloc(sizeof *cur);
    char(*want)[PATH_MAX] = calloc(GO_ROLES, PATH_MAX);
    go_root_view *view = calloc(GO_ROLES, sizeof *view);
    int rc = -1, changed[GO_ROLES] = {0};
    if (!m || !cur || !want || !view) goto out;
    int qk = q_text(m, "SELECT key FROM json_each(?1) WHERE key NOT IN ('working', 'picked', 'backup', 'previews', 'create_markers',"
                       " 'config_only') LIMIT 1", body, NULL, &extra);
    if (qk == -2) {
        rc = bad_request(res, "", "unknown field");
        goto out;
    }
    if (qk != 0) goto out;
    if (extra) {
        rc = bad_request(res, extra, "unknown field");
        goto out;
    }
    go_store_get(a->go, cur);
    for (int r = 0; r < GO_ROLES; r++) {
        char path[32], *t = NULL, *v = NULL;
        snprintf(path, sizeof path, "$.%s", go_role_names[r]);
        if (q_text(m, "SELECT json_type(?1, ?2)", body, path, &t) != 0) goto out;
        int ok = 1;
        if (r < GO_PREVIEWS) {
            if (!t || strcmp(t, "text") != 0) {
                char msg[64];
                snprintf(msg, sizeof msg, "the %s path is required", go_role_names[r]);
                free(t);
                rc = bad_request(res, go_role_names[r], msg);
                goto out;
            }
        } else if (!t) { /* previews omitted: keeps its value */
            snprintf(want[r], PATH_MAX, "%s", cur->root_set[r] ? cur->root[r] : "");
        } else if (strcmp(t, "null") == 0) {
            want[r][0] = '\0';
        } else if (strcmp(t, "text") != 0) {
            ok = 0;
        }
        if (t && strcmp(t, "text") == 0) {
            int qr = q_text(m, "SELECT json_extract(?1, ?2)", body, path, &v);
            if (qr == -2) { /* fsx.ValidRootLocation: no NUL in a path, no control character in a URI */
                char msg[200];
                snprintf(msg, sizeof msg, "the %s path must be a clean absolute path or an okdisk://host/Share URI", go_role_names[r]);
                free(t);
                rc = root_invalid(res, go_role_names[r], "not_absolute", msg);
                goto out;
            }
            if (qr != 0 || !v) ok = 0;
            else if (snprintf(want[r], PATH_MAX, "%s", v) >= PATH_MAX) ok = 0;
            if (ok && r == GO_PREVIEWS && !want[r][0]) {
                free(t);
                free(v);
                rc = root_invalid(res, "previews", "not_absolute",
                                  "the previews path must be a clean absolute path or an okdisk://host/Share URI");
                goto out;
            }
        }
        free(t);
        free(v);
        if (!ok) {
            rc = bad_request(res, go_role_names[r], "previews must be a string or null");
            goto out;
        }
    }
    int create = 0, config_only = 0;
    for (int i = 0; i < 2; i++) {
        const char *key = i ? "$.config_only" : "$.create_markers";
        char *t = NULL;
        if (q_text(m, "SELECT json_type(?1, ?2)", body, key, &t) != 0) goto out;
        if (t && strcmp(t, "true") && strcmp(t, "false")) {
            free(t);
            rc = bad_request(res, key + 2, "must be a boolean");
            goto out;
        }
        *(i ? &config_only : &create) = t && strcmp(t, "true") == 0;
        free(t);
    }
    if (config_only && create) {
        rc = bad_request(res, "create_markers", "config_only cannot be combined with create_markers");
        goto out;
    }
    /* No library yet (go_setup.h): the first successful call creates it, or with config_only
     * saves just the folders (storageapi newLib). */
    int nolib = app_go_no_library(), save_only = config_only;
    if (config_only && !nolib) {
        rc = app_error(res, 409, "library_exists", "a library already exists; save folders without config_only to update its roots");
        goto out;
    }
    /* Shapes, authorization, local folders, overlaps, then remote folders (fsx.CheckRootDir). */
    char cap_hdr[96];
    int cap_ok = ok_req_header(req, "X-OKPhotos-Roots-Cap", cap_hdr, sizeof cap_hdr) == OK_PARAM_OK &&
                 go_store_check_roots_cap(a->go, cap_hdr);
    {
        volatile char *p = cap_hdr;
        for (size_t i = 0; i < sizeof cap_hdr; i++) p[i] = 0;
    }
    for (int r = 0; r < GO_ROLES; r++) {
        const char *p = want[r];
        changed[r] = strcmp(p, cur->root_set[r] ? cur->root[r] : "") != 0 || (nolib && p[0]);
        if (!p[0]) continue;
        int okd = strncmp(p, "okdisk://", 9) == 0;
        char msg[256];
        snprintf(msg, sizeof msg, "the %s path must be a clean absolute path or an okdisk://host/Share URI", go_role_names[r]);
        od_uri u;
        if (okd ? od_uri_parse(p, &u) != 0 : !clean_abs(p)) {
            rc = root_invalid(res, go_role_names[r], "not_absolute", msg);
            goto out;
        }
        if (okd) {
            int allow_hosts = go_store_okdisk_allow_hostnames(a->go);
            int allowed = go_store_okdisk_allowed(a->go, p) || (cap_ok && go_okdisk_host_allowed(&u, allow_hosts));
            if (!allowed) {
                if (allow_hosts) {
                    if (!go_okdisk_host_allowed(&u, 1))
                        snprintf(msg, sizeof msg, "the %s okdisk host is not a valid IP address or DNS/mDNS hostname",
                                 go_role_names[r]);
                    else
                        snprintf(msg, sizeof msg,
                                 "the %s okdisk endpoint is not authorized for this daemon (open OKPhotos from the menu bar to save new okdisk:// folders in Settings, or pass --okdisk via CLI)",
                                 go_role_names[r]);
                } else {
                    snprintf(msg, sizeof msg, "the %s okdisk endpoint is not authorized for this daemon (start it with --okdisk)",
                             go_role_names[r]);
                }
                rc = root_invalid(res, go_role_names[r], "not_authorized", msg);
                goto out;
            }
        }
    }
    for (int r = 0; r < GO_ROLES; r++) {
        if (!want[r][0] || !changed[r] || strncmp(want[r], "okdisk://", 9) == 0) continue;
        const char *p = want[r];
        char msg[200], real[PATH_MAX];
        struct stat st;
        const char *reason = !realpath(p, real) || stat(real, &st) != 0 ? "not_found"
                             : !S_ISDIR(st.st_mode)                     ? "not_dir"
                             : access(real, config_only && r == GO_BACKUP ? R_OK | X_OK : W_OK) != 0 ? "not_writable"
                                                                        : NULL;
        if (reason) {
            snprintf(msg, sizeof msg, "the %s path: %s", go_role_names[r], reason);
            rc = root_invalid(res, go_role_names[r], reason, msg);
            goto out;
        }
    }
    /* The whole new file (overlaps among the roots, STATE, CACHE and temp; config.Validate)
     * BEFORE any remote OKDisk check so invalid/overlapping configs open zero connections. */
    {
        go_file *next = malloc(sizeof *next);
        char param[64], err[600];
        if (!next) goto out;
        *next = *cur;
        roots_arg ra0 = {want, 0};
        apply_roots(next, &ra0);
        char *raw = go_file_marshal(next);
        free(next);
        if (!raw) goto out;
        int bad = go_config_validate(go_store_layout(a->go), raw, param, sizeof param, err, sizeof err);
        free(raw);
        if (bad) {
            const char *role = strncmp(param, "roots.", 6) == 0 ? param + 6 : param;
            const char *colon = strstr(err, ": roots.");
            rc = root_invalid(res, go_role_index(role) >= 0 ? role : "working", "overlap", colon ? colon + 2 : err);
            goto out;
        }
    }
    for (int r = 0; r < GO_ROLES; r++) {
        if (!want[r][0] || !changed[r] || strncmp(want[r], "okdisk://", 9) != 0) continue;
        const char *p = want[r];
        char msg[320], err[160], detail[256] = "";
        od_client *c = go_store_okdisk_for_save(a->go, p, -1, cap_ok, err, sizeof err);
        od_err e = c ? od_check_dir(c) : OD_EINVAL;
        if (c && e != OD_OK) snprintf(detail, sizeof detail, "%s", od_last_detail(c));
        if (c) od_close(c);
        if (e != OD_OK) {
            if (e == OD_ENOTDIR)
                snprintf(msg, sizeof msg, "the %s path: not_dir", go_role_names[r]);
            else if (detail[0])
                snprintf(msg, sizeof msg, "the %s path: not_found (%s)", go_role_names[r], detail);
            else
                snprintf(msg, sizeof msg, "the %s path: not_found", go_role_names[r]);
            rc = root_invalid(res, go_role_names[r], e == OD_ENOTDIR ? "not_dir" : "not_found", msg);
            goto out;
        }
    }
    /* Markers of the changed paths: foreign, in use, missing (409s in that order). */
    long long cnt[2], bytes[2];
    tier_counts(a, cnt, bytes);
    int foreign[GO_ROLES] = {0}, inuse[GO_ROLES] = {0}, missing[GO_ROLES] = {0}, nf = 0, nu = 0, nm = 0;
    char new_id[33] = "";
    if (nolib) {
        /* fsx.InspectRoot of every given path: a marker of this role (of whichever library),
         * of another role (foreign), none (missing), or unreadable (400, never replaced). */
        int marked[GO_ROLES] = {0}, nmarked = 0, ids_differ = 0;
        const char *first_id = NULL;
        for (int r = 0; r < GO_ROLES; r++) {
            if (!want[r][0]) continue;
            go_root_check_ex(a->go, r, want[r], cap_ok, &view[r]);
            if (view[r].marker.valid && strcmp(view[r].marker.role, go_role_names[r]) == 0) {
                marked[r] = 1, nmarked++;
                if (first_id && strcmp(first_id, view[r].marker.library_id) != 0) ids_differ = 1;
                if (!first_id) first_id = view[r].marker.library_id;
            } else if (view[r].marker.valid) {
                foreign[r] = 1, nf++;
            } else if (view[r].marker_missing) {
                missing[r] = 1, nm++;
            } else {
                char msg[400];
                snprintf(msg, sizeof msg, "Cannot read .okphotos/root.json in the %s folder: %s. See the daemon log.", go_role_names[r],
                         view[r].why);
                fprintf(stderr, "okphotos-native: PUT /api/storage/roots: %s marker at %s: %s\n", go_role_names[r], want[r], view[r].why);
                rc = root_invalid(res, go_role_names[r], "marker_unreadable", msg);
                goto out;
            }
        }
        if (!nf && ids_differ)
            for (int r = 0; r < GO_ROLES; r++)
                if (marked[r]) foreign[r] = 1, nf++;
        if (!nf && !config_only) {
            if (marked[GO_WORKING] && marked[GO_PICKED] && marked[GO_BACKUP]) {
                save_only = 1; /* an existing library's folders: never an empty catalog over it */
            } else if (nmarked) {
                for (int r = 0; r < GO_ROLES; r++)
                    if (marked[r]) foreign[r] = 1, nf++;
            }
        }
        if (!save_only) {
            unsigned char rb[16];
            if (app_random_bytes(rb, sizeof rb) != 0) goto out;
            for (int i = 0; i < 16; i++) snprintf(new_id + 2 * i, 3, "%02x", rb[i]);
        }
    }
    for (int r = 0; !nolib && r < GO_ROLES; r++) {
        if (!want[r][0] || !changed[r]) continue;
        go_root_check_ex(a->go, r, want[r], cap_ok, &view[r]);
        if (view[r].state == GO_RV_ONLINE) continue;
        if (view[r].state == GO_RV_FOREIGN) {
            foreign[r] = 1, nf++;
        } else if (view[r].marker_missing) {
            if (r < 2 && cnt[r] > 0) inuse[r] = 1, nu++;
            else missing[r] = 1, nm++;
        } else {
            char msg[400];
            snprintf(msg, sizeof msg, "Cannot read .okphotos/root.json in the %s folder: %s. See the daemon log.", go_role_names[r],
                     view[r].why);
            fprintf(stderr, "okphotos-native: PUT /api/storage/roots: %s marker at %s: %s\n", go_role_names[r], want[r], view[r].why);
            rc = root_invalid(res, go_role_names[r], "marker_unreadable", msg);
            goto out;
        }
    }
    if (nf) {
        rc = roles_conflict(res, "root_foreign", "a path holds the marker of another library or role", foreign);
        goto out;
    }
    if (nu) {
        rc = roles_conflict(res, "root_in_use",
                            "assets are stored on this tier; a new path must carry the tier's marker (the mount point moved)", inuse);
        goto out;
    }
    if (nm && !create && !save_only) {
        rc = roles_conflict(res, "marker_missing", "a path has no OKPhotos marker; confirm the storage location and send create_markers",
                            missing);
        goto out;
    }
    if (save_only) {
        /* config.json only: no catalog, no marker (storageapi saveOnly). */
        char param[64], err[600];
        roots_arg ra = {want, 0};
        int u = go_store_update_ex(a->go, apply_roots, &ra, NULL, NULL, cap_ok, param, sizeof param, err, sizeof err);
        if (u == 1) {
            rc = root_invalid(res, "working", "overlap", err);
            goto out;
        }
        if (u != 0) {
            fprintf(stderr, "okphotos-native: PUT /api/storage/roots: %s\n", err);
            goto out;
        }
        app_jobs_publish(a->jobs, "settings", "{}");
        jb b = {0};
        roots_body(a, &b);
        jb_s(&b, ",\"probe_jobs\":[]}");
        rc = send_jb(res, 200, &b);
        goto out;
    }
    int any = 0;
    for (int r = 0; r < GO_ROLES; r++) any |= changed[r];
    if (any && nolib) {
        /* libraryapi.Create: the catalog first (the library exists from here on, as in Go). */
        char err[600];
        if (app_go_create_library(a, new_id, err, sizeof err) != 0) {
            fprintf(stderr, "okphotos-native: PUT /api/storage/roots: creating the library: %s\n", err);
            goto out;
        }
        fprintf(stderr, "okphotos-native: library %s created\n", new_id);
    }
    if (any) {
        /* fsx.InitRoot for the missing markers, then config.json, then the catalog copy. */
        for (int r = 0; r < GO_ROLES; r++) {
            if (!missing[r]) continue;
            char why[200] = "";
            if (view[r].okdisk) {
                char err[160];
                od_client *c = go_store_okdisk_for_save(a->go, want[r], r, cap_ok, err, sizeof err);
                od_marker mk;
                od_err e = c ? od_init(c, &mk) : OD_EINVAL;
                if (e != OD_OK) snprintf(why, sizeof why, "%s", c ? od_strerror(e) : err);
                if (c) od_close(c);
            } else {
                char real[PATH_MAX];
                int fd = realpath(want[r], real) ? st_open_abs_dir(real) : -errno;
                int e = fd < 0 ? fd : st_marker_write(fd, a->library_id, go_role_names[r]);
                if (fd >= 0) close(fd);
                if (e) snprintf(why, sizeof why, "%s", st_strerror(e));
            }
            if (why[0]) {
                char msg[300], ex[64];
                fprintf(stderr, "okphotos-native: PUT /api/storage/roots: creating the %s marker at %s: %s\n", go_role_names[r], want[r],
                        why);
                snprintf(msg, sizeof msg, "Cannot create .okphotos/root.json in the %s folder: %s. See the daemon log.", go_role_names[r],
                         why);
                char *q = app_json_str(msg);
                jb b = {0};
                snprintf(ex, sizeof ex, "%s", go_role_names[r]);
                jb_f(&b, "{\"error\":\"internal_error\",\"message\":%s,\"param\":\"%s\"}", q ? q : "\"\"", ex);
                free(q);
                rc = send_jb(res, 500, &b);
                goto out;
            }
        }
        char param[64], err[600];
        roots_arg ra = {want, nolib};
        int u = go_store_update_ex(a->go, apply_roots, &ra, a->db, &a->mu, cap_ok, param, sizeof param, err, sizeof err);
        if (u == 1) {
            rc = root_invalid(res, "working", "overlap", err);
            goto out;
        }
        if (u != 0) {
            fprintf(stderr, "okphotos-native: PUT /api/storage/roots: %s\n", err);
            goto out;
        }
        pthread_mutex_lock(&probe_mu);
        for (int r = 0; r < GO_ROLES; r++)
            if (!want[r][0] && probe_last[r]) {
                free(probe_last[r]);
                probe_last[r] = NULL;
            }
        pthread_mutex_unlock(&probe_mu);
        app_jobs_publish(a->jobs, "settings", "{}");
    }
    if (!app_go_no_library()) app_go_policy_ready();
    jb b = {0};
    roots_body(a, &b);
    jb_s(&b, ",\"probe_jobs\":[");
    for (int r = 0, n = 0; r < GO_ROLES; r++) {
        if (!changed[r] || !want[r][0]) continue;
        go_root_view v;
        go_store_root(a->go, r, &v);
        if (v.state != GO_RV_ONLINE) continue;
        long long busy = 0, id = start_probe(a, r, v.path, &busy);
        if (id == 0) id = busy;
        if (id > 0) jb_f(&b, "%s{\"role\":\"%s\",\"job_id\":\"j_%05lld\"}", n++ ? "," : "", go_role_names[r], id);
    }
    jb_s(&b, "]}");
    rc = send_jb(res, 200, &b);
out:
    free(body);
    free(extra);
    free(cur);
    free(want);
    free(view);
    sqlite3_close(m);
    return rc;
}

/* ---- dispatch ------------------------------------------------------------------------------ */

int go_api_handle(app *a, const ok_request *req, ok_response *res)
{
    const char *path = ok_req_path(req), *m = ok_req_method(req);
    int get = strcmp(m, "GET") == 0 || strcmp(m, "HEAD") == 0;
    if (a->layout != APP_LAYOUT_GO || !a->go) return 1;
    int which = strcmp(path, "/api/settings") == 0 ? 1 : strcmp(path, "/api/storage/roots") == 0 ? 2
                : strcmp(path, "/api/storage/roots/probe") == 0                                  ? 3
                                                                                                 : 0;
    if (!which) return 1;
    if (check_no_query(req, res)) return 0;
    /* storageapi opMu: one change of config.json (checks, markers, write) at a time. Held
     * across OKDisk calls but never with a->mu or the store's lock held by this thread. */
    static pthread_mutex_t op_mu = PTHREAD_MUTEX_INITIALIZER;
    int rc;
    switch (which) {
    case 1:
        if (get) return h_settings_get(a, res);
        if (strcmp(m, "PUT") == 0) {
            pthread_mutex_lock(&op_mu);
            rc = h_settings_put(a, req, res);
            pthread_mutex_unlock(&op_mu);
            return rc;
        }
        break;
    case 2:
        if (get) return h_roots_get(a, res);
        if (strcmp(m, "PUT") == 0) {
            pthread_mutex_lock(&op_mu);
            rc = h_roots_put(a, req, res);
            pthread_mutex_unlock(&op_mu);
            return rc;
        }
        break;
    case 3:
        if (strcmp(m, "POST") == 0 && app_go_no_library())
            return app_error(res, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
        if (strcmp(m, "POST") == 0) return h_probe(a, req, res);
        break;
    }
    return app_error(res, 405, "method_not_allowed", "method not allowed for this path");
}
