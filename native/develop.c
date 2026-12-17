/* develop.c - the native Develop module: the 18 C3 endpoints of docs/API.md section 6 (index in
 * internal/server/routes.go) served from libokphoto directly, after internal/develop.
 *
 *   int develop_handle(app *a, const ok_request *req, ok_response *res);
 *
 * returns 1 when the request is not a C3 endpoint, 0 when it was answered, -1 on an internal
 * failure before any answer. Handlers take app.mu around each catalog statement or
 * transaction (edits, history and paste are single transactions) and never hold it while the
 * C core runs. Images, bases and sessions are in dev_session.c, export in dev_export.c.
 * Tests: native/tests/develop.sh (HTTP, against a fresh synthetic root).
 *
 * Gaps (contract points this module cannot meet through the host API it is given):
 *   - Events (wire_events.h, as internal/develop): `develop` on each session state change
 *     (dev_session.c: fetching, decoding, ready, failed, with `full_res` reflecting proxy vs
 *     original availability) and `assets` (reason edit) after a changed edit or paste; edits
 *     bump meta_rev, so sidecar sync sees them.
 *   - Export job (dev_export.c): unit "assets", the API.md 6.6 result via wire_job_result, the
 *     task log of export_batch.go; no refs (Go sets none).
 *   - Export by `filter` resolves the scope with the library's parser and SQL (lib_filter.h,
 *     as GET /api/assets/ids). A filter naming an unknown folder, keyword or collection answers
 *     400 bad_filter; the Go daemon lets that compile error through as 500 internal_error.
 *   - Confinement: export `dest` (and an export preset's dest) must lie in ROOT/export; nothing
 *     outside the root is created or written, and symlinks there are not followed. An existing
 *     Go library (develop_go_layout, native/EXISTING.md "Develop") exports anywhere outside
 *     STATE, CACHE, temp and its roots, checked by inode (dev_export.c open_dest_go).
 *   - Originals & proxies: the tier root or CACHE/originals (app_open_original), in a Go layout
 *     first okphotosd's inbox copy; else the synthetic chart for a stub core only. Matching SSD
 *     proxies (CACHE/proxies, .okpx) are opened directly and written asynchronously for selected
 *     preview bases (respecting cache.proxies_cap_bytes).
 *   - Saved edits (Go layout): storage_publish_plan (EditsChanged) and pv_schedule
 *     (OnEditsSaved); a native root has neither follow-up.
 *   - A dropped HTTP connection does not cancel its render (no API to see it); a newer seq and
 *     closing the session do.
 *   - Prefetch replaces the bounded latest-wins background warmup queue and answers 204
 *     immediately (non-blocking), without holding an HTTP worker or browser connection.
 *   - Name folding (presets) covers Latin, Greek and Cyrillic; other scripts compare as is.
 *   - Body errors from app_body are all 400 invalid_json (413/415 are the host's to send).
 *   - No shutdown hook: sessions and bases end by idle time and LRU only.
 */
#define _POSIX_C_SOURCE 200809L
#include "dev_internal.h"
#include "pv.h"
#include "wire_events.h"

#include <stdatomic.h>

#include <errno.h>
#include <limits.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_BODY        (1 << 20) /* API.md 1.4                                              */
#define MAX_OUT_DIM     8192      /* API.md 6.3                                              */
#define MAX_PASTE       10000
#define MAX_PRESET_NAME 100

/* app.h "Layouts": this module serves an existing Go library (native/EXISTING.md "Develop"). */
const int develop_go_layout = 1;

/* Other modules' hooks (weak: develop links without them). */
void pv_schedule(app *a, long long asset_id) __attribute__((weak));
void storage_publish_plan(app *a) __attribute__((weak));

/* After changed edits were committed (PUT edit, paste), as the Go daemon's Options: EditsChanged
 * (libraryapi PlanChanged: the sync plan, with its sidecar writes, is recomputed and a `plan`
 * event sent if it changed) and OnEditsSaved (storageapi SchedulePreviews: the shared previews
 * follow). Go layout only (a native root has neither hook). Called without a->mu. The plan is
 * computed on the calling request thread; concurrent savers coalesce into the one computing
 * (Go debounces 200 ms on a goroutine), so no thread outlives the request (shutdown order). */
static atomic_int plan_busy, plan_again;

static void edits_saved(app *a, const long long *ids, size_t n)
{
    if (!a || a->layout != APP_LAYOUT_GO || n == 0) return;
    if (pv_schedule)
        for (size_t i = 0; i < n; i++) pv_schedule(a, ids[i]);
    if (!storage_publish_plan || app_stopping()) return;
    atomic_store(&plan_again, 1);
    for (;;) {
        if (atomic_exchange(&plan_busy, 1)) return; /* the busy one picks plan_again up */
        while (atomic_exchange(&plan_again, 0) && !app_stopping()) storage_publish_plan(a);
        atomic_store(&plan_busy, 0);
        if (!atomic_load(&plan_again) || app_stopping()) return;
    }
}

/* ---- responses -------------------------------------------------------------------------- */

int dv_error(ok_response *res, int status, const char *code, const char *msg, const char *extra)
{
    if (!extra) return app_error(res, status, code, msg);
    ds d = {0};
    ds_puts(&d, "{\"error\":");
    ds_jstrz(&d, code);
    ds_puts(&d, ",\"message\":");
    ds_jstrz(&d, msg);
    ds_puts(&d, extra);
    ds_putc(&d, '}');
    const char *s  = ds_cstr(&d);
    int         rc = s ? app_json(res, status, s) : app_error(res, 500, "internal_error", "out of memory");
    ds_free(&d);
    return rc;
}

/* An error object with extra members (raw JSON values): written with every key in byte order, as
 * the Go daemon marshals its error map (server.HTTPError.With), e.g. {"error","ids","message"}. */
static int dv_error_members(ok_response *res, int status, const char *code, const char *msg, size_t n,
                            const char *const *keys, const char *const *vals)
{
    const char *k[8], *v[8];
    size_t      m = 0;
    k[m] = "error", v[m++] = NULL;
    k[m] = "message", v[m++] = NULL;
    for (size_t i = 0; i < n && m < 8; i++) k[m] = keys[i], v[m++] = vals[i];
    for (size_t i = 1; i < m; i++)
        for (size_t j = i; j > 0 && strcmp(k[j - 1], k[j]) > 0; j--) {
            const char *tk = k[j], *tv = v[j];
            k[j] = k[j - 1], v[j] = v[j - 1];
            k[j - 1] = tk, v[j - 1] = tv;
        }
    ds d = {0};
    for (size_t i = 0; i < m; i++) {
        ds_putc(&d, i ? ',' : '{');
        ds_jstrz(&d, k[i]);
        ds_putc(&d, ':');
        if (!strcmp(k[i], "error") && !v[i]) ds_jstrz(&d, code);
        else if (!strcmp(k[i], "message") && !v[i]) ds_jstrz(&d, msg);
        else ds_puts(&d, v[i] ? v[i] : "null");
    }
    ds_putc(&d, '}');
    const char *s  = ds_cstr(&d);
    int         rc = s ? app_json(res, status, s) : app_error(res, 500, "internal_error", "out of memory");
    ds_free(&d);
    return rc;
}

int dv_bad(ok_response *res, const char *param, const char *fmt, ...)
{
    char    msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    ds d = {0};
    ds_puts(&d, ",\"param\":");
    ds_jstrz(&d, param);
    int rc = dv_error(res, 400, "bad_request", msg, ds_cstr(&d) ? d.p : NULL);
    ds_free(&d);
    return rc;
}

int dv_bad_params(ok_response *res, const okp_err *e)
{
    ds d = {0};
    ds_jstrz(&d, e->field);
    const char *key = "field", *val = ds_cstr(&d);
    int rc = val ? dv_error_members(res, 400, "bad_params", e->msg[0] ? e->msg : "invalid params", 1, &key, &val)
                 : dv_internal(res);
    ds_free(&d);
    return rc;
}

int dv_internal(ok_response *res)
{
    return app_error(res, 500, "internal_error", "internal error; see the daemon log");
}

int dv_not_found_ids(ok_response *res, const long long *ids, size_t n)
{
    ds d = {0};
    ds_putc(&d, '[');
    for (size_t i = 0; i < n; i++) ds_printf(&d, i ? ",%lld" : "%lld", ids[i]);
    ds_putc(&d, ']');
    const char *key = "ids", *val = ds_cstr(&d);
    int rc = val ? dv_error_members(res, 404, "asset_not_found", "no such asset", 1, &key, &val) : dv_internal(res);
    ds_free(&d);
    return rc;
}

static int no_library(ok_response *res)
{
    return app_error(res, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
}

int dv_send(const ok_request *req, ok_response *res, int status, ds *d)
{
    (void)req;
    const char *s  = ds_cstr(d);
    int         rc = s ? app_json(res, status, s) : dv_internal(res);
    if (s && rc != 0) rc = ok_res_bytes(res, status, "application/json", s, d->n);
    ds_free(d);
    return rc;
}

/* ---- request fields --------------------------------------------------------------------- */

static int wrong_type(ok_response *res, const char *prefix, const char *name)
{
    char p[128];
    snprintf(p, sizeof p, "%s%s", prefix, name);
    dv_bad(res, p, "%s has the wrong type", p);
    return -1;
}

static const dj *member(const dj *obj, const char *name)
{
    const dj *m = dj_get(obj, name);
    return dj_is_null(m) ? NULL : m;
}

int dv_f_int(ok_response *res, const dj *obj, const char *prefix, const char *name, long long *v)
{
    const dj *m = member(obj, name);
    if (!m) return 0;
    if (m->t != DJ_NUM || !m->is_int) return wrong_type(res, prefix, name);
    *v = m->i;
    return 1;
}

int dv_f_num(ok_response *res, const dj *obj, const char *prefix, const char *name, double *v)
{
    const dj *m = member(obj, name);
    if (!m) return 0;
    if (m->t != DJ_NUM) return wrong_type(res, prefix, name);
    *v = m->num;
    return 1;
}

int dv_f_bool(ok_response *res, const dj *obj, const char *prefix, const char *name, int *v)
{
    const dj *m = member(obj, name);
    if (!m) return 0;
    if (m->t != DJ_BOOL) return wrong_type(res, prefix, name);
    *v = m->b;
    return 1;
}

static int typed(ok_response *res, const dj *obj, const char *prefix, const char *name, dj_type t, const dj **v)
{
    const dj *m = member(obj, name);
    *v          = NULL;
    if (!m) return 0;
    if (m->t != t) return wrong_type(res, prefix, name);
    *v = m;
    return 1;
}

int dv_f_str(ok_response *res, const dj *obj, const char *prefix, const char *name, const dj **v)
{
    return typed(res, obj, prefix, name, DJ_STR, v);
}

int dv_f_arr(ok_response *res, const dj *obj, const char *prefix, const char *name, const dj **v)
{
    return typed(res, obj, prefix, name, DJ_ARR, v);
}

int dv_f_obj(ok_response *res, const dj *obj, const char *prefix, const char *name, const dj **v)
{
    return typed(res, obj, prefix, name, DJ_OBJ, v);
}

int dv_f_known(ok_response *res, const dj *obj, const char *prefix, const char *const *allowed)
{
    for (size_t i = 0; i < obj->n; i++) {
        int ok = 0;
        for (const char *const *a = allowed; *a; a++)
            if (strcmp(*a, obj->keys[i]) == 0) ok = 1;
        if (!ok) {
            char p[160];
            snprintf(p, sizeof p, "%s%s", prefix, obj->keys[i]);
            dv_bad(res, p, "unknown field \"%s\"", p);
            return -1;
        }
    }
    return 0;
}

/* An int64 array whose elements are all integers; -1 after answering. */
static int int_list(ok_response *res, const dj *arr, const char *name, long long **out, size_t *n)
{
    *out = NULL;
    *n   = 0;
    if (!arr) return 0;
    long long *v = malloc((arr->n ? arr->n : 1) * sizeof *v);
    if (!v) return dv_internal(res), -1;
    for (size_t i = 0; i < arr->n; i++) {
        const dj *e = arr->items[i];
        if (e->t != DJ_NUM || !e->is_int) {
            free(v);
            return wrong_type(res, "", name);
        }
        v[i] = e->i;
    }
    *out = v;
    *n   = arr->n;
    return 0;
}

/* Rejects query parameters other than `allowed` (NULL-terminated; API.md 1.4). */
static int check_query(const ok_request *req, ok_response *res, const char *const *allowed)
{
    const char *q = ok_req_query(req);
    while (q && *q) {
        const char *amp = strchr(q, '&');
        size_t      len = amp ? (size_t)(amp - q) : strlen(q);
        size_t      kl  = 0;
        while (kl < len && q[kl] != '=') kl++;
        if (kl > 0) {
            char key[128];
            size_t o = 0;
            for (size_t i = 0; i < kl && o + 1 < sizeof key; i++) {
                if (q[i] == '+') key[o++] = ' ';
                else if (q[i] == '%' && i + 2 < kl) {
                    unsigned v;
                    if (sscanf(q + i + 1, "%2x", &v) == 1) key[o++] = (char)v, i += 2;
                    else key[o++] = q[i];
                } else key[o++] = q[i];
            }
            key[o] = '\0';
            int ok = 0;
            for (const char *const *a = allowed; a && *a; a++)
                if (strcmp(*a, key) == 0) ok = 1;
            if (!ok) return dv_bad(res, key, "unknown query parameter \"%s\"", key), -1;
        }
        if (!amp) break;
        q = amp + 1;
    }
    return 0;
}

/* Reads the JSON object body. NULL after answering. *buf must be freed. */
static dj *read_body(const ok_request *req, ok_response *res, char **buf)
{
    *buf = NULL;
    if (app_body(req, buf, MAX_BODY) != 0 || !*buf) {
        free(*buf);
        *buf = NULL;
        dv_error(res, 400, "invalid_json", "request body is not valid JSON", NULL);
        return NULL;
    }
    int oom = 0;
    dj *doc = dj_parse(*buf, strlen(*buf), &oom);
    if (!doc || doc->t != DJ_OBJ) {
        if (oom) dv_internal(res);
        else dv_error(res, 400, "invalid_json", "request body must be a single JSON object", NULL);
        dj_free(doc);
        free(*buf);
        *buf = NULL;
        return NULL;
    }
    return doc;
}

/* DELETE endpoints take no body or {} (server.DecodeEmptyBody). */
static int empty_body(const ok_request *req, ok_response *res)
{
    char cl[32];
    if (ok_req_header(req, "Content-Length", cl, sizeof cl) != OK_PARAM_OK || strcmp(cl, "0") == 0) return 0;
    char *buf;
    dj   *doc = read_body(req, res, &buf);
    if (!doc) return -1;
    int rc = 0;
    if (doc->n) {
        dv_bad(res, doc->keys[0], "unknown field \"%s\"", doc->keys[0]);
        rc = -1;
    }
    dj_free(doc);
    free(buf);
    return rc;
}

/* A params member: absent/null -> *json NULL (0); an object that the core accepts (1); -1
 * after answering 400. Its bytes stay in the request buffer. */
static int params_member(ok_response *res, const dj *body, const char **json, size_t *len)
{
    const dj *m = dj_get(body, "params");
    *json       = NULL;
    *len        = 0;
    if (dj_is_null(m)) return 0;
    if (m->t != DJ_OBJ) return dv_bad(res, "params", "params must be an object or null"), -1;
    okp_err     e;
    okp_params *p = dv_params_parse(m->raw, m->rawlen, &e);
    if (!p) return (e.status == OKP_E_PARAMS ? dv_bad_params(res, &e) : dv_internal(res)), -1;
    free(p);
    *json = m->raw;
    *len  = m->rawlen;
    return 1;
}

static int parse_id(const char *s, long long *out)
{
    if (*s == '+') s++;
    if (!*s) return -1;
    long long v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return -1;
        if (v > (LLONG_MAX - (*s - '0')) / 10) return -1;
        v = v * 10 + (*s - '0');
    }
    *out = v;
    return v >= 1 ? 0 : -1;
}

/* ---- stored edits (API.md 6.1) ---------------------------------------------------------- */

static void edit_json(ds *d, const dv_edit *e)
{
    ds_printf(d, "{\"id\":%lld,\"edit_rev\":%lld,\"meta_rev\":%lld,\"params\":", e->id, e->edit_rev, e->meta_rev);
    ds_puts(d, e->params ? e->params : "null");
    ds_puts(d, ",\"updated_at\":");
    if (e->params && e->updated_at && *e->updated_at) ds_jstrz(d, e->updated_at);
    else ds_puts(d, "null");
    ds_putc(d, '}');
}

static int get_edit(app *a, const ok_request *req, ok_response *res, long long id)
{
    if (check_query(req, res, NULL) < 0) return 0;
    dv_edit e;
    pthread_mutex_lock(&a->mu);
    int rc = a->db ? dv_db_get_edit_locked(a, id, &e) : 2;
    pthread_mutex_unlock(&a->mu);
    if (rc == 2) return no_library(res);
    if (rc == 1) return dv_not_found_ids(res, &id, 1);
    if (rc < 0) return dv_internal(res);
    ds d = {0};
    edit_json(&d, &e);
    dv_edit_free(&e);
    return dv_send(req, res, 200, &d);
}

static int unsupported(ok_response *res, const char *reason)
{
    char msg[96];
    snprintf(msg, sizeof msg, "this file cannot be developed (%s)", reason);
    ds d = {0};
    ds_puts(&d, ",\"reason\":");
    ds_jstrz(&d, reason);
    int rc = dv_error(res, 409, "unsupported_file", msg, ds_cstr(&d) ? d.p : NULL);
    ds_free(&d);
    return rc;
}

static int put_edit(app *a, const ok_request *req, ok_response *res, long long id)
{
    static const char *const allowed[] = {"params", "base_rev", "label", NULL};
    if (check_query(req, res, NULL) < 0) return 0;
    char *buf;
    dj   *body = read_body(req, res, &buf);
    if (!body) return 0;
    char     *canon = NULL;
    long long base_rev;
    int       has_base = 0;
    const dj *label    = NULL;
    int       rc       = 0;
    if (dv_f_known(res, body, "", allowed) < 0 || (has_base = dv_f_int(res, body, "", "base_rev", &base_rev)) < 0 ||
        dv_f_str(res, body, "", "label", &label) < 0)
        goto out;
    const dj *pm = dj_get(body, "params");
    if (!pm) {
        rc = dv_bad(res, "params", "params is required (an object, or null to reset)");
        goto out;
    }
    if (pm->t != DJ_NULL) {
        if (pm->t != DJ_OBJ) {
            rc = dv_bad(res, "params", "params must be an object or null");
            goto out;
        }
        okp_err e;
        int     st = dv_params_canon(pm->raw, pm->rawlen, 0, &canon, &e);
        if (st != OKP_OK) {
            rc = st == OKP_E_PARAMS ? dv_bad_params(res, &e) : dv_internal(res);
            goto out;
        }
    }
    if (label && label->slen == 0) {
        rc = dv_bad(res, "label", "label must not be empty");
        goto out;
    }
    if (label && strlen(label->s) != label->slen) {
        rc = dv_bad(res, "label", "label must be at most 60 characters");
        goto out;
    }
    dv_asset x   = {0};
    dv_edit  e   = {0};
    int      changed = 0, r;
    pthread_mutex_lock(&a->mu);
    if (!a->db) r = 100;
    else if (dv_db_begin(a) != 0) r = -1;
    else {
        r = dv_db_asset_locked(a, id, &x);
        if (r == 0 && x.reason[0]) r = 101;
        if (r == 0) r = dv_db_put_edit_locked(a, id, canon, has_base ? &base_rev : NULL, label ? label->s : NULL, &e, &changed);
        if (r == DV_PUT_OK) {
            if (dv_db_commit(a) != 0) r = -1;
        } else {
            dv_db_rollback(a);
        }
    }
    pthread_mutex_unlock(&a->mu);
    if (r == 100) rc = no_library(res);
    else if (r == 101) rc = unsupported(res, x.reason);
    else if (r == 1) rc = dv_not_found_ids(res, &id, 1);
    else if (r == DV_PUT_LABEL) rc = dv_bad(res, "label", "label must be at most 60 characters");
    else if (r == DV_PUT_CONFLICT) {
        char rev[24];
        snprintf(rev, sizeof rev, "%lld", e.edit_rev);
        const char *keys[2] = {"edit_rev", "params"}, *vals[2] = {rev, e.params ? e.params : "null"};
        rc = dv_error_members(res, 409, "edit_conflict", "the edit changed since base_rev; reload it", 2, keys, vals);
    } else if (r != DV_PUT_OK) rc = dv_internal(res);
    else {
        /* edits.go handlePutEdit: an `assets` event (reason edit) when the edit changed */
        if (changed) {
            wire_ev_assets("edit", &id, 1, &x.folder_id, 1);
            edits_saved(a, &id, 1);
        }
        ds d = {0};
        edit_json(&d, &e);
        rc = dv_send(req, res, 200, &d);
    }
    dv_asset_free(&x);
    dv_edit_free(&e);
out:
    free(canon);
    dj_free(body);
    free(buf);
    return rc;
}

static int history(app *a, const ok_request *req, ok_response *res, long long id)
{
    static const char *const allowed[] = {"limit", NULL};
    if (check_query(req, res, allowed) < 0) return 0;
    char   v[32];
    size_t vl;
    long   limit = 100;
    int    pr    = ok_req_param(req, "limit", v, sizeof v, &vl);
    if (pr == OK_PARAM_OK) {
        char *end;
        errno = 0;
        limit = strtol(v, &end, 10);
        if (!*v || *end || errno || limit < 1 || limit > 500) pr = OK_PARAM_INVALID;
    }
    if (pr != OK_PARAM_OK && pr != OK_PARAM_MISSING) return dv_bad(res, "limit", "limit must be an integer from 1 to 500");
    ds d = {0};
    ds_puts(&d, "{\"items\":[");
    int rc = 0;
    pthread_mutex_lock(&a->mu);
    if (!a->db) rc = 2;
    else {
        sqlite3_stmt *st;
        rc = -1;
        if (sqlite3_prepare_v2(a->db, "SELECT count(*) FROM assets WHERE id = ?", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, id);
            if (sqlite3_step(st) == SQLITE_ROW) rc = sqlite3_column_int64(st, 0) ? 0 : 1;
            sqlite3_finalize(st);
        }
        if (rc == 0 && sqlite3_prepare_v2(a->db,
                                          "SELECT rev, at, label, params FROM edit_history WHERE asset_id = ? "
                                          "ORDER BY rev DESC LIMIT ?",
                                          -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, id);
            sqlite3_bind_int64(st, 2, limit);
            int s, first = 1;
            while ((s = sqlite3_step(st)) == SQLITE_ROW) {
                ds_printf(&d, "%s{\"rev\":%lld,\"at\":", first ? "" : ",", (long long)sqlite3_column_int64(st, 0));
                first = 0;
                ds_jstrz(&d, (const char *)sqlite3_column_text(st, 1));
                ds_puts(&d, ",\"label\":");
                ds_jstrz(&d, (const char *)sqlite3_column_text(st, 2));
                ds_puts(&d, ",\"params\":");
                if (sqlite3_column_type(st, 3) == SQLITE_NULL) ds_puts(&d, "null");
                else ds_putn(&d, (const char *)sqlite3_column_text(st, 3), (size_t)sqlite3_column_bytes(st, 3));
                ds_putc(&d, '}');
            }
            if (s != SQLITE_DONE) rc = -1;
            sqlite3_finalize(st);
        } else if (rc == 0) rc = -1;
    }
    pthread_mutex_unlock(&a->mu);
    if (rc != 0) {
        ds_free(&d);
        return rc == 2 ? no_library(res) : rc == 1 ? dv_not_found_ids(res, &id, 1) : dv_internal(res);
    }
    ds_puts(&d, "]}");
    return dv_send(req, res, 200, &d);
}

/* ---- paste and sync (API.md 6.5) -------------------------------------------------------- */

typedef struct target {
    long long id, folder;
    int       found, updated;
    char      reason[24];
    char     *defaults; /* image defaults resolved before the transaction                     */
} target;

static int cmp_pair(const void *x, const void *y)
{
    const long long *a = x, *b = y;
    if (a[0] != b[0]) return a[0] < b[0] ? -1 : 1;
    return a[1] < b[1] ? -1 : a[1] > b[1];
}

/* edits.go paste: an `assets` event (reason edit) for the updated assets and their folders,
 * after the commit. Go lists the folders from a map (any order); here in first-seen order. */
static void paste_event(app *a, const target *t, size_t n)
{
    long long *ids = malloc((n ? n : 1) * sizeof *ids), *folders = malloc((n ? n : 1) * sizeof *folders);
    size_t     ni = 0, nf = 0;
    for (size_t i = 0; ids && folders && i < n; i++) {
        if (!t[i].updated) continue;
        ids[ni++] = t[i].id;
        size_t k  = 0;
        while (k < nf && folders[k] != t[i].folder) k++;
        if (k == nf) folders[nf++] = t[i].folder;
    }
    if (ids && folders && ni) wire_ev_assets("edit", ids, ni, folders, nf);
    if (ids && ni) edits_saved(a, ids, ni);
    free(ids);
    free(folders);
}

static int paste(app *a, const ok_request *req, ok_response *res)
{
    static const char *const allowed[] = {"from", "params", "to", "groups", NULL};
    if (check_query(req, res, NULL) < 0) return 0;
    char *buf;
    dj   *body = read_body(req, res, &buf);
    if (!body) return 0;
    long long *to = NULL, from = 0;
    size_t     nto = 0, nids = 0;
    char      *source = NULL;
    target    *t      = NULL;
    const dj  *toa = NULL, *groups = NULL;
    int        rc = 0, has_from;
    ds         out = {0};
    if (dv_f_known(res, body, "", allowed) < 0 || (has_from = dv_f_int(res, body, "", "from", &from)) < 0 ||
        dv_f_arr(res, body, "", "to", &toa) < 0 || dv_f_arr(res, body, "", "groups", &groups) < 0 ||
        int_list(res, toa, "to", &to, &nto) < 0)
        goto out;
    for (size_t i = 0; groups && i < groups->n; i++)
        if (groups->items[i]->t != DJ_STR) {
            wrong_type(res, "", "groups");
            goto out;
        }
    const dj *pm         = dj_get(body, "params");
    int       has_params = !dj_is_null(pm);
    if (has_from == has_params) {
        rc = dv_bad(res, "from", "give exactly one of from and params");
        goto out;
    }
    if (nto < 1 || nto > MAX_PASTE) {
        rc = dv_bad(res, "to", "to must list 1 to 10000 asset ids");
        goto out;
    }
    unsigned mask;
    int      is_all;
    if (dv_groups_parse(groups, &mask, &is_all) < 0) {
        rc = dv_bad(res, "groups",
                    "groups must be a non-empty list of profile, wb, tone, curve, presence, color, hsl, crop, lens, "
                    "sharpen, or [\"all\"]");
        goto out;
    }
    okp_err e;
    if (has_params) {
        if (pm->t != DJ_OBJ) {
            rc = dv_bad(res, "params", "params must be an object or null");
            goto out;
        }
        int st = dv_params_canon(pm->raw, pm->rawlen, 1, &source, &e);
        if (st != OKP_OK) {
            rc = st == OKP_E_PARAMS ? dv_bad_params(res, &e) : dv_internal(res);
            goto out;
        }
    } else {
        dv_asset x;
        pthread_mutex_lock(&a->mu);
        int r = a->db ? dv_db_asset_locked(a, from, &x) : 2;
        pthread_mutex_unlock(&a->mu);
        if (r != 0) {
            rc = r == 2 ? no_library(res) : r == 1 ? dv_not_found_ids(res, &from, 1) : dv_internal(res);
            goto out;
        }
        char *doc = x.edit_json ? strdup(x.edit_json) : dv_image_defaults(a, &x);
        dv_asset_free(&x);
        if (!doc) {
            rc = dv_internal(res);
            goto out;
        }
        int st = dv_params_canon(doc, strlen(doc), 1, &source, &e);
        free(doc);
        if (st != OKP_OK) {
            rc = st == OKP_E_PARAMS ? dv_bad_params(res, &e) : dv_internal(res);
            goto out;
        }
    }
    /* Distinct targets in request order. */
    if (!(t = calloc(nto, sizeof *t))) {
        rc = dv_internal(res);
        goto out;
    }
    {
        /* (id, position) pairs sorted by id: the first position of each id is kept. */
        long long(*pairs)[2] = malloc(nto * sizeof *pairs);
        unsigned char *keep  = calloc(nto, 1);
        if (!pairs || !keep) {
            free(pairs);
            free(keep);
            rc = dv_internal(res);
            goto out;
        }
        for (size_t i = 0; i < nto; i++) pairs[i][0] = to[i], pairs[i][1] = (long long)i;
        qsort(pairs, nto, sizeof *pairs, cmp_pair);
        for (size_t i = 0; i < nto; i++)
            if (i == 0 || pairs[i][0] != pairs[i - 1][0]) keep[pairs[i][1]] = 1;
        for (size_t i = 0; i < nto; i++)
            if (keep[i]) t[nids++].id = to[i];
        free(pairs);
        free(keep);
    }
    /* The image defaults of targets without a stored edit, outside the transaction (a lookup
     * may open an original). */
    for (size_t i = 0; i < nids; i++) {
        dv_asset x;
        pthread_mutex_lock(&a->mu);
        int r = a->db ? dv_db_asset_locked(a, t[i].id, &x) : 2;
        pthread_mutex_unlock(&a->mu);
        if (r == 2) {
            rc = no_library(res);
            goto out;
        }
        if (r < 0) {
            rc = dv_internal(res);
            goto out;
        }
        if (r == 0) {
            if (!x.edit_json && !x.reason[0] && !(t[i].defaults = dv_image_defaults(a, &x))) {
                dv_asset_free(&x);
                rc = dv_internal(res);
                goto out;
            }
            dv_asset_free(&x);
        }
    }
    /* One transaction for every target: all or nothing. */
    ds upd = {0}, skp = {0};
    int fail = 0; /* 0 ok, 1 not found, 2 params, 3 internal, 4 no library */
    okp_err pe = {0};
    pthread_mutex_lock(&a->mu);
    if (!a->db) fail = 4;
    else if (dv_db_begin(a) != 0) fail = 3;
    else {
        size_t nmissing = 0;
        for (size_t i = 0; i < nids && !fail; i++) {
            dv_asset x;
            int      r = dv_db_asset_locked(a, t[i].id, &x);
            if (r < 0) fail = 3;
            else if (r == 1) t[i].found = 0, nmissing++;
            else {
                t[i].found  = 1;
                t[i].folder = x.folder_id;
                snprintf(t[i].reason, sizeof t[i].reason, "%s", x.reason);
                dv_asset_free(&x);
            }
        }
        if (!fail && nmissing) fail = 1;
        int fu = 1, fs = 1;
        for (size_t i = 0; i < nids && !fail; i++) {
            if (t[i].reason[0]) {
                ds_printf(&skp, "%s{\"id\":%lld,\"reason\":\"unsupported_file\"}", fs ? "" : ",", t[i].id);
                fs = 0;
                continue;
            }
            dv_edit cur;
            if (dv_db_get_edit_locked(a, t[i].id, &cur) != 0) {
                fail = 3;
                break;
            }
            char *full = NULL, *merged = NULL;
            char *generic = NULL;
            const char *doc = cur.params ? cur.params : t[i].defaults;
            if (!doc) {
                okp_buf b = OKP_BUF_INIT;
                if (okp_params_default(NULL, &b, &pe) == OKP_OK && (generic = malloc(b.len + 1))) {
                    memcpy(generic, b.data, b.len);
                    generic[b.len] = '\0';
                }
                okp_buf_free(&b);
                doc = generic;
            }
            int st = doc ? dv_params_canon(doc, strlen(doc), 1, &full, &pe) : OKP_E_NOMEM;
            if (st == OKP_OK) st = dv_params_merge(full, source, mask, &merged, &pe);
            free(full);
            free(generic);
            dv_edit_free(&cur);
            if (st != OKP_OK) {
                fail = st == OKP_E_PARAMS ? 2 : 3;
                free(merged);
                break;
            }
            dv_edit ne;
            int     changed;
            int     r = dv_db_put_edit_locked(a, t[i].id, merged, NULL, "Paste", &ne, &changed);
            free(merged);
            if (r != DV_PUT_OK) {
                dv_edit_free(&ne);
                fail = 3;
                break;
            }
            if (!changed) {
                ds_printf(&skp, "%s{\"id\":%lld,\"reason\":\"unchanged\"}", fs ? "" : ",", t[i].id);
                fs = 0;
            } else {
                ds_printf(&upd, "%s{\"id\":%lld,\"edit_rev\":%lld,\"meta_rev\":%lld}", fu ? "" : ",", t[i].id,
                          ne.edit_rev, ne.meta_rev);
                fu = 0;
                t[i].updated = 1;
            }
            dv_edit_free(&ne);
        }
        if (!fail && dv_db_commit(a) != 0) fail = 3;
        if (fail) dv_db_rollback(a);
    }
    pthread_mutex_unlock(&a->mu);
    if (fail == 1) {
        long long *missing = malloc(nids * sizeof *missing);
        size_t     nm      = 0;
        for (size_t i = 0; missing && i < nids; i++)
            if (!t[i].found) missing[nm++] = t[i].id;
        rc = missing ? dv_not_found_ids(res, missing, nm) : dv_internal(res);
        free(missing);
    } else if (fail == 2) rc = dv_bad_params(res, &pe);
    else if (fail == 4) rc = no_library(res);
    else if (fail) rc = dv_internal(res);
    else {
        paste_event(a, t, nids);
        ds_puts(&out, "{\"updated\":[");
        if (upd.n) ds_putn(&out, upd.p, upd.n);
        ds_puts(&out, "],\"skipped\":[");
        if (skp.n) ds_putn(&out, skp.p, skp.n);
        ds_puts(&out, "]}");
        if (upd.oom || skp.oom) out.oom = 1;
        rc = dv_send(req, res, 200, &out);
    }
    ds_free(&upd);
    ds_free(&skp);
out:
    ds_free(&out);
    for (size_t i = 0; t && i < nids; i++) free(t[i].defaults);
    free(t);
    free(to);
    free(source);
    dj_free(body);
    free(buf);
    return rc;
}

/* ---- presets (API.md 6.5) --------------------------------------------------------------- */

static void preset_row(ds *d, sqlite3_stmt *st)
{
    ds_printf(d, "{\"id\":%lld,\"name\":", (long long)sqlite3_column_int64(st, 0));
    ds_jstrz(d, (const char *)sqlite3_column_text(st, 1));
    ds_puts(d, ",\"groups\":");
    ds_putn(d, (const char *)sqlite3_column_text(st, 2), (size_t)sqlite3_column_bytes(st, 2));
    ds_puts(d, ",\"params\":");
    ds_putn(d, (const char *)sqlite3_column_text(st, 3), (size_t)sqlite3_column_bytes(st, 3));
    ds_puts(d, ",\"created_at\":");
    ds_jstrz(d, (const char *)sqlite3_column_text(st, 4));
    ds_putc(d, '}');
}

static int presets_list(app *a, const ok_request *req, ok_response *res)
{
    if (check_query(req, res, NULL) < 0) return 0;
    ds d = {0};
    ds_puts(&d, "{\"presets\":[");
    int rc = -1;
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st;
    if (!a->db) rc = 2;
    else if (sqlite3_prepare_v2(a->db, "SELECT id, name, groups, params, created_at FROM presets ORDER BY name_fold, id",
                                -1, &st, NULL) == SQLITE_OK) {
        int s, first = 1;
        while ((s = sqlite3_step(st)) == SQLITE_ROW) {
            if (!first) ds_putc(&d, ',');
            first = 0;
            preset_row(&d, st);
        }
        rc = s == SQLITE_DONE ? 0 : -1;
        sqlite3_finalize(st);
    }
    pthread_mutex_unlock(&a->mu);
    if (rc) {
        ds_free(&d);
        return rc == 2 ? no_library(res) : dv_internal(res);
    }
    ds_puts(&d, "]}");
    return dv_send(req, res, 200, &d);
}

static int preset_not_found(ok_response *res)
{
    return app_error(res, 404, "preset_not_found", "no such preset");
}

static int presets_save(app *a, const ok_request *req, ok_response *res)
{
    static const char *const allowed[] = {"id", "name", "groups", "params", NULL};
    if (check_query(req, res, NULL) < 0) return 0;
    char *buf;
    dj   *body = read_body(req, res, &buf);
    if (!body) return 0;
    long long id = 0;
    int       has_id, rc = 0;
    const dj *name = NULL, *groups = NULL;
    char     *canon = NULL, *only = NULL, *fold = NULL;
    ds        gj = {0}, d = {0};
    if (dv_f_known(res, body, "", allowed) < 0 || (has_id = dv_f_int(res, body, "", "id", &id)) < 0 ||
        dv_f_str(res, body, "", "name", &name) < 0 || dv_f_arr(res, body, "", "groups", &groups) < 0)
        goto out;
    for (size_t i = 0; groups && i < groups->n; i++)
        if (groups->items[i]->t != DJ_STR) {
            wrong_type(res, "", "groups");
            goto out;
        }
    long runes = name ? dj_utf8_count(name->s, name->slen) : -1;
    if (!name || name->slen == 0 || runes < 1 || runes > MAX_PRESET_NAME || strlen(name->s) != name->slen) {
        rc = dv_bad(res, "name", "name must be 1 to 100 characters");
        goto out;
    }
    unsigned mask;
    int      is_all;
    if (dv_groups_parse(groups, &mask, &is_all) < 0) {
        rc = dv_bad(res, "groups",
                    "groups must be a non-empty list of profile, wb, tone, curve, presence, color, hsl, crop, lens, "
                    "sharpen, or [\"all\"]");
        goto out;
    }
    const dj *pm = dj_get(body, "params");
    if (dj_is_null(pm)) {
        rc = dv_bad(res, "params", "params is required");
        goto out;
    }
    if (pm->t != DJ_OBJ) {
        rc = dv_bad(res, "params", "params must be an object or null");
        goto out;
    }
    okp_err e;
    int     st = dv_params_canon(pm->raw, pm->rawlen, 0, &canon, &e);
    if (st == OKP_OK) st = dv_params_only(canon, mask, &only, &e);
    if (st != OKP_OK) {
        rc = st == OKP_E_PARAMS ? dv_bad_params(res, &e) : dv_internal(res);
        goto out;
    }
    dv_groups_json(&gj, mask, is_all);
    if (!(fold = dv_fold(name->s)) || !ds_cstr(&gj)) {
        rc = dv_internal(res);
        goto out;
    }
    char now[32];
    dv_now(now);
    int r = 0; /* 0 ok, 1 not found, 2 conflict, 3 internal, 4 no library */
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *s = NULL;
    if (!a->db) r = 4;
    else if (dv_db_begin(a) != 0) r = 3;
    else {
        int sr;
        if (has_id) {
            if (sqlite3_prepare_v2(a->db,
                                   "UPDATE presets SET name = ?, name_fold = ?, groups = ?, params = ?, updated_at = ? "
                                   "WHERE id = ?",
                                   -1, &s, NULL) != SQLITE_OK)
                r = 3;
            else {
                sqlite3_bind_text(s, 1, name->s, -1, SQLITE_STATIC);
                sqlite3_bind_text(s, 2, fold, -1, SQLITE_STATIC);
                sqlite3_bind_text(s, 3, gj.p, -1, SQLITE_STATIC);
                sqlite3_bind_text(s, 4, only, -1, SQLITE_STATIC);
                sqlite3_bind_text(s, 5, now, -1, SQLITE_STATIC);
                sqlite3_bind_int64(s, 6, id);
                sr = sqlite3_step(s);
                if (sr == SQLITE_CONSTRAINT || sqlite3_extended_errcode(a->db) == SQLITE_CONSTRAINT_UNIQUE) r = 2;
                else if (sr != SQLITE_DONE) r = 3;
                else if (sqlite3_changes(a->db) == 0) r = 1;
                sqlite3_finalize(s);
            }
        } else {
            if (sqlite3_prepare_v2(a->db,
                                   "INSERT INTO presets(name, name_fold, groups, params, created_at, updated_at) "
                                   "VALUES(?,?,?,?,?,?)",
                                   -1, &s, NULL) != SQLITE_OK)
                r = 3;
            else {
                sqlite3_bind_text(s, 1, name->s, -1, SQLITE_STATIC);
                sqlite3_bind_text(s, 2, fold, -1, SQLITE_STATIC);
                sqlite3_bind_text(s, 3, gj.p, -1, SQLITE_STATIC);
                sqlite3_bind_text(s, 4, only, -1, SQLITE_STATIC);
                sqlite3_bind_text(s, 5, now, -1, SQLITE_STATIC);
                sqlite3_bind_text(s, 6, now, -1, SQLITE_STATIC);
                sr = sqlite3_step(s);
                if (sr == SQLITE_CONSTRAINT || sqlite3_extended_errcode(a->db) == SQLITE_CONSTRAINT_UNIQUE) r = 2;
                else if (sr != SQLITE_DONE) r = 3;
                else id = sqlite3_last_insert_rowid(a->db);
                sqlite3_finalize(s);
            }
        }
        if (r == 0 && sqlite3_prepare_v2(a->db, "SELECT id, name, groups, params, created_at FROM presets WHERE id = ?",
                                         -1, &s, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, id);
            if (sqlite3_step(s) == SQLITE_ROW) {
                ds_puts(&d, "{\"preset\":");
                preset_row(&d, s);
                ds_putc(&d, '}');
            } else r = 3;
            sqlite3_finalize(s);
        } else if (r == 0) r = 3;
        if (r == 0) {
            if (dv_db_commit(a) != 0) r = 3;
        } else dv_db_rollback(a);
    }
    pthread_mutex_unlock(&a->mu);
    if (r == 1) rc = preset_not_found(res);
    else if (r == 2) rc = app_error(res, 409, "conflict", "a preset with this name exists");
    else if (r == 3) rc = dv_internal(res);
    else if (r == 4) rc = no_library(res);
    else rc = dv_send(req, res, 200, &d);
out:
    ds_free(&gj);
    ds_free(&d);
    free(canon);
    free(only);
    free(fold);
    dj_free(body);
    free(buf);
    return rc;
}

static int presets_delete(app *a, const ok_request *req, ok_response *res, const char *seg)
{
    if (check_query(req, res, NULL) < 0 || empty_body(req, res) < 0) return 0;
    long long id;
    if (parse_id(seg, &id) < 0) return preset_not_found(res);
    int r = -1, n = 0;
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *st;
    if (!a->db) r = 2;
    else if (sqlite3_prepare_v2(a->db, "DELETE FROM presets WHERE id = ?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, id);
        if (sqlite3_step(st) == SQLITE_DONE) r = 0, n = sqlite3_changes(a->db);
        sqlite3_finalize(st);
    }
    pthread_mutex_unlock(&a->mu);
    if (r == 2) return no_library(res);
    if (r) return dv_internal(res);
    if (!n) return preset_not_found(res);
    return app_json(res, 200, "{\"deleted\":1}");
}

/* ---- sessions (API.md 6.2 to 6.4) ------------------------------------------------------- */

static int open_session(app *a, const ok_request *req, ok_response *res)
{
    static const char *const allowed[] = {"id", NULL};
    if (check_query(req, res, NULL) < 0) return 0;
    char *buf;
    dj   *body = read_body(req, res, &buf);
    if (!body) return 0;
    long long id;
    int       rc = 0, has;
    if (dv_f_known(res, body, "", allowed) < 0 || (has = dv_f_int(res, body, "", "id", &id)) < 0) goto out;
    if (!has) {
        rc = dv_bad(res, "id", "id is required");
        goto out;
    }
    dv_asset x;
    pthread_mutex_lock(&a->mu);
    int r = a->db ? dv_db_asset_locked(a, id, &x) : 2;
    pthread_mutex_unlock(&a->mu);
    if (r != 0) {
        rc = r == 2 ? no_library(res) : r == 1 ? dv_not_found_ids(res, &id, 1) : dv_internal(res);
        goto out;
    }
    dv_edit e = {.id = id, .edit_rev = x.edit_rev, .meta_rev = x.meta_rev, .params = x.edit_json};
    rc        = dv_open(a, req, res, &x, &e);
    dv_asset_free(&x);
out:
    dj_free(body);
    free(buf);
    return rc;
}

static int close_session(app *a, const ok_request *req, ok_response *res)
{
    (void)a;
    static const char *const allowed[] = {"session", NULL};
    if (check_query(req, res, NULL) < 0) return 0;
    char *buf;
    dj   *body = read_body(req, res, &buf);
    if (!body) return 0;
    const dj *sid = NULL;
    int       rc  = 0;
    if (dv_f_known(res, body, "", allowed) < 0 || dv_f_str(res, body, "", "session", &sid) < 0) goto out;
    if (!sid) {
        rc = dv_bad(res, "session", "session is required");
        goto out;
    }
    dv_close(sid->s);
    rc = app_json(res, 200, "{\"closed\":true}");
out:
    dj_free(body);
    free(buf);
    return rc;
}

static int prefetch(app *a, const ok_request *req, ok_response *res)
{
    static const char *const allowed[] = {"asset_ids", NULL};
    if (check_query(req, res, NULL) < 0) return 0;
    char *buf;
    dj   *body = read_body(req, res, &buf);
    if (!body) return 0;
    const dj  *arr = NULL;
    long long *ids = NULL;
    size_t     n   = 0;
    int        rc  = 0;
    if (dv_f_known(res, body, "", allowed) < 0 || dv_f_arr(res, body, "", "asset_ids", &arr) < 0 ||
        int_list(res, arr, "asset_ids", &ids, &n) < 0)
        goto out;
    if (n == 0 || n > 3) {
        rc = dv_bad(res, "asset_ids", "expected one to three asset IDs");
        goto out;
    }
    for (size_t i = 0; i < n; i++)
        for (size_t k = 0; k <= i; k++)
            if (ids[i] <= 0 || (k < i && ids[k] == ids[i])) {
                rc = dv_bad(res, "asset_ids", "IDs must be distinct and positive");
                goto out;
            }
    dv_prefetch(a, ids, n);
    /* API.md 6.2: 204 No Content, no Content-Type (developapi WriteHeader(204)). ok_res_empty
     * came with OkCore 0.4; an older host cannot send 204 and gets an empty object. */
#if OK_VERSION_MAJOR > 0 || OK_VERSION_MINOR >= 4
    if (ok_res_empty(res, 204) != 0) rc = dv_internal(res);
#else
    if (ok_res_bytes(res, 204, "application/json", "", 0) != 0) rc = app_json(res, 200, "{}");
#endif
out:
    free(ids);
    dj_free(body);
    free(buf);
    return rc;
}

/* flags: an array holding only "no_crop" (render.go parseFlags). */
static int parse_flags(ok_response *res, const dj *obj, const char *prefix, const char *name, int *no_crop)
{
    const dj *fl;
    char      p[64];
    snprintf(p, sizeof p, "%s%s", prefix, name);
    *no_crop = 0;
    if (dv_f_arr(res, obj, prefix, name, &fl) < 0) return -1;
    for (size_t i = 0; fl && i < fl->n; i++) {
        if (fl->items[i]->t != DJ_STR) return wrong_type(res, prefix, name);
        if (strcmp(fl->items[i]->s, "no_crop") != 0) return dv_bad(res, p, "%s may only hold \"no_crop\"", p), -1;
        *no_crop = 1;
    }
    return 0;
}

static int parse_view(ok_response *res, const dj *body, dv_view *v)
{
    static const char *const allowed[] = {"x", "y", "w", "h", "out_w", "out_h", "flags", NULL};
    const dj                *vj        = dj_get(body, "view");
    memset(v, 0, sizeof *v);
    if (dj_is_null(vj)) return dv_bad(res, "view", "view is required"), -1;
    if (vj->t != DJ_OBJ) return dv_bad(res, "view", "view must be an object"), -1;
    if (dv_f_known(res, vj, "view.", allowed) < 0) return -1;
    int hx, hy, hw, hh, ow, oh;
    long long iw = 0, ih = 0;
    if ((hx = dv_f_num(res, vj, "view.", "x", &v->x)) < 0 || (hy = dv_f_num(res, vj, "view.", "y", &v->y)) < 0 ||
        (hw = dv_f_num(res, vj, "view.", "w", &v->w)) < 0 || (hh = dv_f_num(res, vj, "view.", "h", &v->h)) < 0 ||
        (ow = dv_f_int(res, vj, "view.", "out_w", &iw)) < 0 || (oh = dv_f_int(res, vj, "view.", "out_h", &ih)) < 0)
        return -1;
    (void)hx, (void)hy;
    if (!hw) return dv_bad(res, "view.w", "view.w is required"), -1;
    if (!hh) return dv_bad(res, "view.h", "view.h is required"), -1;
    const double tol = 1e-6;
    if (v->x < 0 || v->x >= 1) return dv_bad(res, "view.x", "view.x must be from 0 to below 1"), -1;
    if (v->y < 0 || v->y >= 1) return dv_bad(res, "view.y", "view.y must be from 0 to below 1"), -1;
    if (!(v->w > 0) || v->x + v->w > 1 + tol)
        return dv_bad(res, "view.w", "view.w must be above 0 with x + w at most 1"), -1;
    if (!(v->h > 0) || v->y + v->h > 1 + tol)
        return dv_bad(res, "view.h", "view.h must be above 0 with y + h at most 1"), -1;
    if (v->w > 1 - v->x) v->w = 1 - v->x;
    if (v->h > 1 - v->y) v->h = 1 - v->y;
    if (!ow) return dv_bad(res, "view.out_w", "view.out_w is required"), -1;
    if (iw < 1 || iw > MAX_OUT_DIM) return dv_bad(res, "view.out_w", "view.out_w must be from 1 to %d", MAX_OUT_DIM), -1;
    if (!oh) return dv_bad(res, "view.out_h", "view.out_h is required"), -1;
    if (ih < 1 || ih > MAX_OUT_DIM) return dv_bad(res, "view.out_h", "view.out_h must be from 1 to %d", MAX_OUT_DIM), -1;
    v->out_w = (uint32_t)iw;
    v->out_h = (uint32_t)ih;
    return parse_flags(res, vj, "view.", "flags", &v->no_crop);
}

static int render(app *a, const ok_request *req, ok_response *res, int which)
{
    static const char *const r_allowed[] = {"session", "seq", "params", "view", "fmt", "quality", NULL};
    static const char *const h_allowed[] = {"session", "seq", "params", NULL};
    static const char *const w_allowed[] = {"session", "params", "x", "y", "flags", NULL};
    if (check_query(req, res, NULL) < 0) return 0;
    char *buf;
    dj   *body = read_body(req, res, &buf);
    if (!body) return 0;
    const dj   *sid = NULL, *fmt = NULL;
    long long   seq = 0, quality = 85;
    int         rc = 0, has_seq = 0, has_q = 0;
    const char *pj;
    size_t      pl;
    if (dv_f_known(res, body, "", which == 0 ? r_allowed : which == 1 ? h_allowed : w_allowed) < 0 ||
        dv_f_str(res, body, "", "session", &sid) < 0)
        goto out;
    if (which != 2 && (has_seq = dv_f_int(res, body, "", "seq", &seq)) < 0) goto out;
    if (which == 0 && (dv_f_str(res, body, "", "fmt", &fmt) < 0 || (has_q = dv_f_int(res, body, "", "quality", &quality)) < 0))
        goto out;
    if (!sid) {
        rc = dv_bad(res, "session", "session is required");
        goto out;
    }
    if (which != 2 && (!has_seq || seq < 0)) {
        rc = dv_bad(res, "seq", "seq is required: an integer of 0 or more");
        goto out;
    }
    if (which == 0) {
        if (fmt && strcmp(fmt->s, "rgba8") != 0 && strcmp(fmt->s, "jpeg") != 0) {
            rc = dv_bad(res, "fmt", "fmt must be \"rgba8\" or \"jpeg\"");
            goto out;
        }
        if (has_q && (quality < 1 || quality > 100)) {
            rc = dv_bad(res, "quality", "quality must be from 1 to 100");
            goto out;
        }
        dv_view v;
        if (parse_view(res, body, &v) < 0 || params_member(res, body, &pj, &pl) < 0) goto out;
        rc = dv_render(a, req, res, sid->s, seq, pj, pl, &v, fmt && strcmp(fmt->s, "jpeg") == 0, (int)quality);
    } else if (which == 1) {
        if (params_member(res, body, &pj, &pl) < 0) goto out;
        rc = dv_histogram(a, req, res, sid->s, seq, pj, pl);
    } else {
        double x = -1, y = -1;
        int    hx, hy, no_crop;
        if ((hx = dv_f_num(res, body, "", "x", &x)) < 0 || (hy = dv_f_num(res, body, "", "y", &y)) < 0) goto out;
        if (!hx || !(x >= 0 && x <= 1)) {
            rc = dv_bad(res, "x", "x must be a number from 0 to 1");
            goto out;
        }
        if (!hy || !(y >= 0 && y <= 1)) {
            rc = dv_bad(res, "y", "y must be a number from 0 to 1");
            goto out;
        }
        if (parse_flags(res, body, "", "flags", &no_crop) < 0 || params_member(res, body, &pj, &pl) < 0) goto out;
        rc = dv_wbpick(a, req, res, sid->s, pj, pl, x, y, no_crop);
    }
out:
    dj_free(body);
    free(buf);
    return rc;
}

/* ---- routing ---------------------------------------------------------------------------- */

static int method_not_allowed(ok_response *res)
{
    return app_error(res, 405, "method_not_allowed", "method not allowed for this path");
}

/* One path segment after prefix, up to the next '/' or the end; copied into seg. */
static const char *segment(const char *path, const char *prefix, char *seg, size_t cap)
{
    size_t pl = strlen(prefix);
    if (strncmp(path, prefix, pl) != 0) return NULL;
    const char *s = path + pl, *e = strchr(s, '/');
    size_t      n = e ? (size_t)(e - s) : strlen(s);
    if (n == 0 || n >= cap) return NULL;
    memcpy(seg, s, n);
    seg[n] = '\0';
    return s + n;
}

int develop_handle(app *a, const ok_request *req, ok_response *res)
{
    const char *path = ok_req_path(req), *m = ok_req_method(req);
    if (!path || !m || strncmp(path, "/api/", 5) != 0) return 1;
    int get = !strcmp(m, "GET") || !strcmp(m, "HEAD"), post = !strcmp(m, "POST");
    int put = !strcmp(m, "PUT"), del = !strcmp(m, "DELETE");
    char        seg[64];
    const char *rest;
    enum { NONE, EDIT, HISTORY, OPEN, PREFETCH, CLOSE, RENDER, HIST, WBPICK, PASTE, PRESETS, PRESET_ID,
           XPRESETS, XPRESET_ID, GPU, EXPORT } route = NONE;
    if ((rest = segment(path, "/api/assets/", seg, sizeof seg))) {
        if (!strcmp(rest, "/edit")) route = EDIT;
        else if (!strcmp(rest, "/edit/history")) route = HISTORY;
    } else if (!strcmp(path, "/api/develop/open")) route = OPEN;
    else if (!strcmp(path, "/api/develop/prefetch")) route = PREFETCH;
    else if (!strcmp(path, "/api/develop/close")) route = CLOSE;
    else if (!strcmp(path, "/api/develop/render")) route = RENDER;
    else if (!strcmp(path, "/api/develop/histogram")) route = HIST;
    else if (!strcmp(path, "/api/develop/wb-pick")) route = WBPICK;
    else if (!strcmp(path, "/api/edits/paste")) route = PASTE;
    else if (!strcmp(path, "/api/presets")) route = PRESETS;
    else if (!strcmp(path, "/api/export/presets")) route = XPRESETS;
    else if (!strcmp(path, "/api/export/gpu")) route = GPU;
    else if (!strcmp(path, "/api/export")) route = EXPORT;
    else if ((rest = segment(path, "/api/export/presets/", seg, sizeof seg)) && !*rest) route = XPRESET_ID;
    else if ((rest = segment(path, "/api/presets/", seg, sizeof seg)) && !*rest) route = PRESET_ID;
    if (route == NONE) return 1;

    if (dv_core_init(a) != 0) return -1;
    dv_sweep();
    long long id = 0;
    switch (route) {
    case EDIT:
        if (!get && !put) return method_not_allowed(res);
        if (parse_id(seg, &id) < 0) return dv_bad(res, "id", "id must be a positive integer");
        return get ? get_edit(a, req, res, id) : put_edit(a, req, res, id);
    case HISTORY:
        if (!get) return method_not_allowed(res);
        if (parse_id(seg, &id) < 0) return dv_bad(res, "id", "id must be a positive integer");
        return history(a, req, res, id);
    case OPEN: return post ? open_session(a, req, res) : method_not_allowed(res);
    case PREFETCH: return post ? prefetch(a, req, res) : method_not_allowed(res);
    case CLOSE: return post ? close_session(a, req, res) : method_not_allowed(res);
    case RENDER: return post ? render(a, req, res, 0) : method_not_allowed(res);
    case HIST: return post ? render(a, req, res, 1) : method_not_allowed(res);
    case WBPICK: return post ? render(a, req, res, 2) : method_not_allowed(res);
    case PASTE: return post ? paste(a, req, res) : method_not_allowed(res);
    case PRESETS:
        if (get) return presets_list(a, req, res);
        return post ? presets_save(a, req, res) : method_not_allowed(res);
    case PRESET_ID: return del ? presets_delete(a, req, res, seg) : method_not_allowed(res);
    case XPRESETS:
        if (get) return dv_export_presets_list(a, req, res);
        if (!post) return method_not_allowed(res);
        {
            if (check_query(req, res, NULL) < 0) return 0;
            char *buf;
            dj   *body = read_body(req, res, &buf);
            if (!body) return 0;
            int rc = dv_export_presets_save(a, req, res, body);
            dj_free(body);
            free(buf);
            return rc;
        }
    case XPRESET_ID:
        if (!del) return method_not_allowed(res);
        if (check_query(req, res, NULL) < 0 || empty_body(req, res) < 0) return 0;
        if (parse_id(seg, &id) < 0) return preset_not_found(res);
        return dv_export_presets_delete(a, req, res, id);
    case GPU:
        if (!get) return method_not_allowed(res);
        if (check_query(req, res, NULL) < 0) return 0;
        return app_json(res, 200, okp_export_gpu_available() ? "{\"available\":true}" : "{\"available\":false}");
    case EXPORT:
        if (!post) return method_not_allowed(res);
        {
            if (check_query(req, res, NULL) < 0) return 0;
            char *buf;
            dj   *body = read_body(req, res, &buf);
            if (!body) return 0;
            int rc = dv_export_start(a, req, res, body);
            dj_free(body);
            free(buf);
            return rc;
        }
    case NONE: break;
    }
    return 1;
}
