/* storage.c - native storage engine: endpoint dispatch (docs/API.md 8, internal/server/routes.go
 * "Storage (C4)"), startup recovery, and the helpers every st_*.c file shares.
 *
 * Everything works only inside the app ROOT, a canonical, symlink-free directory:
 *   ROOT/state/catalog/okphotos.db   the catalog (a->db), the only memory of the engine
 *   ROOT/originals/<dir>             tier roots (working, picked), each with .okphotos/root.json
 *   ROOT/backup[/<dir>]              the backup root (marker only; backups are another module)
 *   ROOT/inbox/<import_id>/<sha>.<ext>   imported originals not yet stored
 *   ROOT/cache/<kind>/ab/cd/...      SSD cache; ROOT/cache/tmp/st-* staging
 *   ROOT/temp                        default temporary directory
 * Paths outside these trees are refused (fail closed), never followed through symlinks. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "st_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *const st_roles[ST_ROLES] = {"working", "picked", "backup", "previews"};

/* ---- per-app state ------------------------------------------------------------------------- */

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static st_state *g_states[8];

st_state *st_get(app *a) {
    pthread_mutex_lock(&g_mu);
    st_state *found = NULL;
    for (size_t i = 0; i < OK_COUNTOF(g_states); i++)
        if (g_states[i] && g_states[i]->a == a) { found = g_states[i]; break; }
    if (!found) {
        for (size_t i = 0; i < OK_COUNTOF(g_states); i++) {
            if (g_states[i]) continue;
            st_state *s = calloc(1, sizeof *s);
            if (!s) break;
            s->a = a;
            s->rootfd = -1;
            pthread_mutex_init(&s->mu, NULL);
            pthread_mutex_init(&s->exec, NULL);
            snprintf(s->unusable, sizeof s->unusable, "storage recovery has not run");
            g_states[i] = found = s;
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return found;
}

int st_ready(st_state *st, ok_response *res) {
    pthread_mutex_lock(&st->mu);
    char why[320];
    snprintf(why, sizeof why, "%s", st->unusable);
    pthread_mutex_unlock(&st->mu);
    if (!why[0]) return 0;
    st_err(res, 503, "unavailable", why, NULL);
    return 1;
}

/* ---- responses ----------------------------------------------------------------------------- */

int st_send(ok_response *res, int status, sb *b) {
    char *s = sb_take(b);
    if (!s) return app_error(res, 500, "internal_error", "out of memory") < 0 ? -1 : 0;
    int r = app_json(res, status, s);
    free(s);
    return r < 0 ? -1 : 0;
}

int st_err(ok_response *res, int status, const char *code, const char *msg, const char *extra) {
    if (!extra || !*extra) return app_error(res, status, code, msg) < 0 ? -1 : 0;
    sb b;
    sb_init(&b);
    sb_puts(&b, "{\"error\":");
    sb_jstr(&b, code);
    sb_puts(&b, ",\"message\":");
    sb_jstr(&b, msg);
    sb_puts(&b, ",");
    sb_puts(&b, extra);
    sb_puts(&b, "}");
    return st_send(res, status, &b);
}

int st_bad(ok_response *res, const char *param, const char *msg) {
    sb x;
    sb_init(&x);
    sb_puts(&x, "\"param\":");
    sb_jstr(&x, param);
    char *e = sb_take(&x);
    int r = st_err(res, 400, "bad_request", msg, e ? e : "");
    free(e);
    return r;
}

int st_internal(ok_response *res, const char *what) {
    fprintf(stderr, "storage: internal error: %s\n", what);
    return st_err(res, 500, "internal_error", "internal error; see the daemon log", NULL);
}

int st_body(const ok_request *req, ok_response *res, sj **out) {
    char *raw = NULL;
    *out = NULL;
    if (app_body(req, &raw, 1 << 20) != 0) {
        free(raw);
        st_err(res, 400, "invalid_json", "body is not one JSON object", NULL);
        return -1;
    }
    sj *v = sj_parse(raw ? raw : "", raw ? strlen(raw) : 0);
    free(raw);
    if (!v || v->t != SJ_OBJ) {
        sj_free(v);
        st_err(res, 400, "invalid_json", "body is not one JSON object", NULL);
        return -1;
    }
    *out = v;
    return 0;
}

int st_check_query(const ok_request *req, ok_response *res, const char *const *allowed) {
    char bad[64];
    static const char *const none[] = {NULL};
    if (st_query_keys_ok(ok_req_query(req), allowed ? allowed : none, bad, sizeof bad)) return 0;
    char msg[128];
    snprintf(msg, sizeof msg, "unknown query parameter %s", bad);
    st_bad(res, bad, msg);
    return -1;
}

void st_job_id(long long id, char out[32]) { snprintf(out, 32, "j_%05lld", id); }

/* ---- database ------------------------------------------------------------------------------ */

int st_exec_locked(sqlite3 *db, const char *sql) {
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "storage: sql %s: %s\n", sql, err ? err : sqlite3_errmsg(db));
        sqlite3_free(err);
        return -1;
    }
    return 0;
}

int st_begin_locked(sqlite3 *db) { return st_exec_locked(db, "BEGIN IMMEDIATE"); }
int st_commit_locked(sqlite3 *db) {
    if (st_exec_locked(db, "COMMIT") == 0) return 0;
    st_rollback_locked(db);
    return -1;
}
void st_rollback_locked(sqlite3 *db) {
    if (!sqlite3_get_autocommit(db)) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
}

long long st_scalar_locked(sqlite3 *db, const char *sql, long long arg, int *ok) {
    sqlite3_stmt *s = NULL;
    long long v = 0;
    int good = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) == SQLITE_OK) {
        if (sqlite3_bind_parameter_count(s) >= 1) sqlite3_bind_int64(s, 1, arg);
        int rc = sqlite3_step(s);
        if (rc == SQLITE_ROW) { v = sqlite3_column_int64(s, 0); good = 1; }
        else if (rc == SQLITE_DONE) good = 1;
    } else {
        fprintf(stderr, "storage: sql %s: %s\n", sql, sqlite3_errmsg(db));
    }
    sqlite3_finalize(s);
    if (ok) *ok = good;
    return v;
}

char *st_dup(const char *s) { return s ? strdup(s) : NULL; }

char *st_col_dup(sqlite3_stmt *s, int i) {
    const unsigned char *t = sqlite3_column_text(s, i);
    return t ? strdup((const char *)t) : NULL;
}

char *st_setting_locked(sqlite3 *db, const char *key) {
    sqlite3_stmt *s = NULL;
    char *v = NULL;
    if (sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = ?", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_text(s, 1, key, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(s) == SQLITE_ROW) v = st_col_dup(s, 0);
    }
    sqlite3_finalize(s);
    return v;
}

int st_setting_put_locked(sqlite3 *db, const char *key, const char *value) {
    sqlite3_stmt *s = NULL;
    const char *sql = value ? "INSERT INTO settings(key, value) VALUES(?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value"
                            : "DELETE FROM settings WHERE key = ?";
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(s, 1, key, -1, SQLITE_TRANSIENT);
    if (value) sqlite3_bind_text(s, 2, value, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    return rc == SQLITE_DONE ? 0 : -1;
}

int st_reconcile_locked(sqlite3 *db, app_reconcile *r) {
    if (app_reconcile_locked(db, r) != 0) return 1;
    return r->needed ? 1 : 0;
}

int st_reconcile_held(ok_response *res, const char *what) {
    char msg[400];
    snprintf(msg, sizeof msg,
             "%s is held: a restore installed an older catalog, so the tier roots must be reconciled first. Verify both "
             "tier roots (POST /api/storage/verify); storage actions resume when a complete verify finds nothing (apply its "
             "repair plan, then verify again)",
             what);
    return st_err(res, 409, "reconcile_needed", msg, NULL);
}

int st_has_library_locked(sqlite3 *db) {
    char *v = st_setting_locked(db, "library_id");
    int ok = v && strlen(v) == 32;
    free(v);
    return ok;
}

void st_settings_locked(sqlite3 *db, st_settings *s) {
    memset(s, 0, sizeof *s);
    strcpy(s->policy, "manual");
    s->cap[1] = 1000000000LL; /* previews */
    s->cap[4] = 1000000000LL; /* proxies */
    s->inbox_min_free = 20000000000LL;
    char *raw = st_setting_locked(db, "config");
    sj *v = raw ? sj_parse(raw, strlen(raw)) : NULL;
    free(raw);
    if (!v) return;
    const sj *ap = sj_get(sj_get(v, "apply"), "policy");
    if (ap && ap->t == SJ_STR && strlen(ap->s) < sizeof s->policy) strcpy(s->policy, ap->s);
    const sj *ad = sj_get(v, "auto_demote");
    if (ad && ad->t == SJ_BOOL) s->auto_demote = ad->b;
    const sj *vf = sj_get(v, "verify");
    if (vf && vf->t == SJ_STR && !strcmp(vf->s, "size")) s->verify_size = 1;
    const sj *c = sj_get(v, "cache");
    static const char *const keys[5] = {NULL, "previews_cap_bytes", "embedded_cap_bytes", "originals_cap_bytes", "proxies_cap_bytes"};
    for (int i = 1; i < 5; i++) {
        const sj *x = sj_get(c, keys[i]);
        if (x && x->t == SJ_NUM && x->is_int && x->i >= 0) s->cap[i] = x->i;
    }
    const sj *im = sj_get(c, "inbox_min_free_bytes");
    if (im && im->t == SJ_NUM && im->is_int && im->i >= 0) s->inbox_min_free = im->i;
    sj_free(v);
}

/* ---- assets -------------------------------------------------------------------------------- */

#define ASSET_COLS "id, sha256, size, kind, name, tier, stored_path, want_tier, want_path, trashed_at, " \
    "meta_rev, sidecar_rev_stored, edit_rev, rating, flag, label, edit_json, local_state, import_id, " \
    "damaged, ifnull(copy_of, 0), live_ops, captured_at, captured_offset, imported_at, " \
    "EXISTS (SELECT 1 FROM asset_keywords k WHERE k.asset_id = assets.id)"

static void cpy(char *dst, size_t cap, const unsigned char *t) {
    snprintf(dst, cap, "%s", t ? (const char *)t : "");
}

int st_asset_load_locked(sqlite3 *db, long long id, st_asset *a) {
    memset(a, 0, sizeof *a);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT " ASSET_COLS " FROM assets WHERE id = ?", -1, &s, NULL) != SQLITE_OK) {
        fprintf(stderr, "storage: asset query: %s\n", sqlite3_errmsg(db));
        return -1;
    }
    sqlite3_bind_int64(s, 1, id);
    int rc = sqlite3_step(s);
    if (rc != SQLITE_ROW) { sqlite3_finalize(s); return rc == SQLITE_DONE ? 1 : -1; }
    a->id = sqlite3_column_int64(s, 0);
    if (sqlite3_column_bytes(s, 1) == 32) memcpy(a->sha, sqlite3_column_blob(s, 1), 32);
    st_hex(a->sha, 32, a->shahex);
    a->size = sqlite3_column_int64(s, 2);
    cpy(a->kind, sizeof a->kind, sqlite3_column_text(s, 3));
    a->name = st_col_dup(s, 4);
    cpy(a->tier, sizeof a->tier, sqlite3_column_text(s, 5));
    a->stored_path = st_col_dup(s, 6);
    cpy(a->want_tier, sizeof a->want_tier, sqlite3_column_text(s, 7));
    a->want_path = st_col_dup(s, 8);
    a->trashed_at = st_col_dup(s, 9);
    a->meta_rev = sqlite3_column_int64(s, 10);
    a->sidecar_rev_stored = sqlite3_column_int64(s, 11);
    a->edit_rev = sqlite3_column_int64(s, 12);
    a->rating = sqlite3_column_int(s, 13);
    cpy(a->flag, sizeof a->flag, sqlite3_column_text(s, 14));
    cpy(a->label, sizeof a->label, sqlite3_column_text(s, 15));
    a->edit_json = st_col_dup(s, 16);
    cpy(a->local_state, sizeof a->local_state, sqlite3_column_text(s, 17));
    a->import_id = st_col_dup(s, 18);
    a->damaged = sqlite3_column_int(s, 19);
    a->copy_of = sqlite3_column_int64(s, 20);
    a->live_ops = sqlite3_column_int64(s, 21);
    a->captured_at = st_col_dup(s, 22);
    a->captured_offset = st_col_dup(s, 23);
    a->imported_at = st_col_dup(s, 24);
    a->has_keywords = sqlite3_column_int(s, 25);
    sqlite3_finalize(s);
    if (!a->name || !a->stored_path || !a->want_path) { st_asset_free(a); return -1; }
    return 0;
}

void st_asset_free(st_asset *a) {
    free(a->name); free(a->stored_path); free(a->want_path); free(a->trashed_at); free(a->edit_json);
    free(a->import_id); free(a->captured_at); free(a->captured_offset); free(a->imported_at);
    memset(a, 0, sizeof *a);
}

int st_asset_meta_default(const st_asset *a) {
    return a->rating == 0 && !strcmp(a->flag, "none") && !strcmp(a->label, "none") && !a->has_keywords && !a->edit_json;
}

const char *st_asset_plan_kind(const st_asset *a) {
    if (a->copy_of) return "";
    if (!a->tier[0]) return "store";
    if (a->trashed_at) return strncmp(a->stored_path, ST_TRASH_DIR "/", 16) ? "trash" : "";
    if (!strcmp(a->tier, "working") && !strcmp(a->want_tier, "picked")) return "promote";
    if (!strcmp(a->tier, "picked") && !strcmp(a->want_tier, "working")) return "demote";
    if (strcmp(a->want_path, a->stored_path)) return "move";
    if (a->meta_rev != a->sidecar_rev_stored) return "sidecar_put";
    return "";
}

/* The sidecar of STORAGE.md 9 (field order of internal/storage Sidecar, two-space indent). */
char *st_sidecar_json_locked(sqlite3 *db, const st_asset *a, time_t now) {
    if (st_asset_meta_default(a)) return NULL;
    char wt[32];
    st_fmt_time(now, wt);
    sb b;
    sb_init(&b);
    sb_puts(&b, "{\n  \"format\": \"okphotos-sidecar\",\n  \"version\": 1,\n  \"sha256\": ");
    sb_jstr(&b, a->shahex);
    sb_printf(&b, ",\n  \"size\": %lld,\n  \"name\": ", a->size);
    sb_jstr(&b, a->name);
    sb_printf(&b, ",\n  \"meta_rev\": %lld,\n  \"marks\": {\n    \"rating\": %d,\n    \"flag\": ", a->meta_rev, a->rating);
    sb_jstr(&b, a->flag);
    sb_puts(&b, ",\n    \"label\": ");
    sb_jstr(&b, a->label);
    sb_puts(&b, "\n  },\n  \"keywords\": [");
    sqlite3_stmt *s = NULL;
    int nk = 0;
    if (sqlite3_prepare_v2(db, "SELECT k.name FROM asset_keywords ak JOIN keywords k ON k.id = ak.keyword_id "
                               "WHERE ak.asset_id = ? ORDER BY k.name_fold, k.id", -1, &s, NULL) != SQLITE_OK) {
        sb_free(&b);
        return NULL;
    }
    sqlite3_bind_int64(s, 1, a->id);
    int rc;
    while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
        sb_puts(&b, nk++ ? ",\n    " : "\n    ");
        sb_jstr(&b, (const char *)sqlite3_column_text(s, 0));
    }
    sqlite3_finalize(s);
    if (rc != SQLITE_DONE) { sb_free(&b); return NULL; }
    sb_puts(&b, nk ? "\n  ]" : "]");
    sb_printf(&b, ",\n  \"edit_rev\": %lld,\n  \"edit\": ", a->edit_rev);
    if (a->edit_json) {
        sj *chk = sj_parse(a->edit_json, strlen(a->edit_json));
        if (!chk) { sb_free(&b); return NULL; } /* never write a sidecar with broken JSON */
        sj_free(chk);
        sb_puts(&b, a->edit_json);
    } else {
        sb_puts(&b, "null");
    }
    sb_puts(&b, ",\n  \"captured_at\": ");
    sb_jstr(&b, a->captured_at && *a->captured_at ? a->captured_at : NULL);
    sb_puts(&b, ",\n  \"captured_offset\": ");
    sb_jstr(&b, a->captured_offset && *a->captured_offset ? a->captured_offset : NULL);
    sb_puts(&b, ",\n  \"imported_at\": ");
    sb_jstr(&b, a->imported_at ? a->imported_at : "");
    sb_printf(&b, ",\n  \"written_at\": \"%s\"\n}\n", wt);
    return sb_take(&b);
}

/* Deletes an asset row and what hangs on it, whatever foreign_keys is set to (forget, empty
 * trash). A stack keeps a top. */
int st_asset_delete_locked(sqlite3 *db, long long id) {
    static const char *const sql[] = {
        "DELETE FROM asset_keywords WHERE asset_id IN (SELECT id FROM assets WHERE id = ?1 OR copy_of = ?1)",
        "DELETE FROM collection_assets WHERE asset_id IN (SELECT id FROM assets WHERE id = ?1 OR copy_of = ?1)",
        "DELETE FROM edit_history WHERE asset_id IN (SELECT id FROM assets WHERE id = ?1 OR copy_of = ?1)",
        "UPDATE ops SET asset_id = NULL WHERE asset_id IN (SELECT id FROM assets WHERE id = ?1 OR copy_of = ?1)",
        "UPDATE verify_findings SET asset_id = NULL WHERE asset_id IN (SELECT id FROM assets WHERE id = ?1 OR copy_of = ?1)",
        "UPDATE import_files SET asset_id = NULL WHERE asset_id IN (SELECT id FROM assets WHERE id = ?1 OR copy_of = ?1)",
        "UPDATE import_files SET dup_of = NULL WHERE dup_of IN (SELECT id FROM assets WHERE id = ?1 OR copy_of = ?1)",
        "DELETE FROM assets WHERE copy_of = ?1",
        NULL};
    long long stack = 0;
    int ok;
    stack = st_scalar_locked(db, "SELECT ifnull(stack_id, 0) FROM assets WHERE id = ?", id, &ok);
    if (!ok) return -1;
    for (int i = 0; sql[i]; i++) {
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, sql[i], -1, &s, NULL) != SQLITE_OK) {
            /* a table that does not exist in this catalog is fine (older native schema) */
            sqlite3_finalize(s);
            continue;
        }
        sqlite3_bind_int64(s, 1, id);
        int rc = sqlite3_step(s);
        sqlite3_finalize(s);
        if (rc != SQLITE_DONE) return -1;
    }
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM assets WHERE id = ?", -1, &s, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_int64(s, 1, id);
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    if (rc != SQLITE_DONE) return -1;
    if (stack) {
        long long tops = st_scalar_locked(db, "SELECT count(*) FROM assets WHERE stack_id = ? AND stack_top = 1", stack, &ok);
        if (ok && tops == 0) {
            s = NULL;
            if (sqlite3_prepare_v2(db, "UPDATE assets SET stack_top = 1 WHERE id = (SELECT min(id) FROM assets WHERE stack_id = ?)",
                                   -1, &s, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(s, 1, stack);
                sqlite3_step(s);
            }
            sqlite3_finalize(s);
        }
    }
    return 0;
}

/* ---- cache layout -------------------------------------------------------------------------- */

void st_ext_of(const char *name, char out[16]) {
    const char *dot = strrchr(name, '.');
    size_t n = dot ? strlen(dot + 1) : 0;
    if (!dot || dot == name || n == 0 || n > 10) { strcpy(out, "bin"); return; }
    for (size_t i = 0; i < n; i++) {
        char c = dot[1 + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) { strcpy(out, "bin"); return; }
        out[i] = c;
    }
    out[n] = 0;
}

void st_cache_rel(const char *kind, const char *shahex, const char *ext, char *out, size_t cap) {
    snprintf(out, cap, "%s/%.2s/%.2s/%s.%s", kind, shahex, shahex + 2, shahex, ext);
}

/* ---- roots --------------------------------------------------------------------------------- */

const char *st_root_state_name(int s) {
    switch (s) {
    case ST_ONLINE: return "online";
    case ST_OFFLINE: return "offline";
    case ST_FOREIGN: return "foreign";
    }
    return "unset";
}

int st_role_index(const char *role) {
    for (int i = 0; i < ST_ROLES; i++)
        if (role && !strcmp(role, st_roles[i])) return i;
    return -1;
}

int st_sub_dir(st_state *st, const char *rel, int create) {
    pthread_mutex_lock(&st->mu);
    int rfd = st->rootfd >= 0 ? dup(st->rootfd) : -1;
    pthread_mutex_unlock(&st->mu);
    if (rfd < 0) return -EBADF;
    if (create) {
        int r = st_mkdirall(rfd, rel);
        if (r < 0) { close(rfd); return r; }
    }
    int fd = st_open_dir(rfd, rel);
    close(rfd);
    return fd;
}

/* Maps an absolute path to its place below ROOT: tier roots strictly below ROOT/originals,
 * the backup root at or below ROOT/backup. Returns the relative path or NULL. */
static const char *confined_rel(st_state *st, const char *role, const char *path, char *why, size_t cap) {
    size_t rl = strlen(st->root);
    if (path[0] != '/') { snprintf(why, cap, "not_absolute"); return NULL; }
    if (strncmp(path, st->root, rl) || path[rl] != '/') { snprintf(why, cap, "outside_root"); return NULL; }
    const char *rel = path + rl + 1;
    if (!st_rel_ok(rel, 0)) { snprintf(why, cap, "not_absolute"); return NULL; }
    if (!strcmp(role, "working") || !strcmp(role, "picked")) {
        if (strncmp(rel, "originals/", 10) || !rel[10]) { snprintf(why, cap, "outside_root"); return NULL; }
    } else if (!strcmp(role, "backup")) {
        if (strcmp(rel, "backup") && strncmp(rel, "backup/", 7)) { snprintf(why, cap, "outside_root"); return NULL; }
    } else {
        snprintf(why, cap, "unsupported");
        return NULL;
    }
    return rel;
}

void st_root_resolve(st_state *st, const char *role, const char *path, const char *library_id, st_root *r) {
    memset(r, 0, sizeof *r);
    r->fd = -1;
    snprintf(r->role, sizeof r->role, "%s", role);
    if (!path || !*path) { r->state = ST_UNSET; return; }
    snprintf(r->path, sizeof r->path, "%s", path);
    r->state = ST_OFFLINE;
    char why[32];
    const char *rel = confined_rel(st, role, path, why, sizeof why);
    if (!rel) { snprintf(r->error, sizeof r->error, "path refused (%s)", why); return; }
    int fd = st_sub_dir(st, rel, 0);
    if (fd < 0) { snprintf(r->error, sizeof r->error, "cannot open the folder: %s", st_strerror(fd)); return; }
    int m = st_marker_check(fd, library_id, role, &r->marker);
    if (m == 0) {
        r->has_marker = 1;
        r->state = ST_ONLINE;
        r->fd = fd;
        return;
    }
    if (m == ST_E_FOREIGN) {
        r->has_marker = 1;
        r->state = ST_FOREIGN;
        snprintf(r->error, sizeof r->error, "marker of another library or role");
    } else {
        snprintf(r->error, sizeof r->error, "marker missing");
    }
    close(fd);
}

void st_root_load(st_state *st, const char *role, st_root *r) {
    char key[32];
    snprintf(key, sizeof key, "root.%s", role);
    pthread_mutex_lock(&st->a->mu);
    char *path = st_setting_locked(st->a->db, key);
    char *lib = st_setting_locked(st->a->db, "library_id");
    pthread_mutex_unlock(&st->a->mu);
    st_root_resolve(st, role, path, lib ? lib : "", r);
    if (r->state == ST_ONLINE && !lib) { /* a marker with no library to compare: not ours */
        close(r->fd);
        r->fd = -1;
        r->state = ST_FOREIGN;
    }
    free(path);
    free(lib);
}

void st_root_close(st_root *r) {
    if (r->fd >= 0) close(r->fd);
    r->fd = -1;
}

/* ---- job slots ----------------------------------------------------------------------------- */

unsigned st_slot_take(st_state *st, int slot, const char *kind, long long *busy_job) {
    pthread_mutex_lock(&st->mu);
    unsigned *tok = slot == 0 ? &st->excl_token : slot == 1 ? &st->runner_token : &st->probe_token[slot - 2];
    long long *job = slot == 0 ? &st->excl_job : slot == 1 ? &st->runner_job : &st->probe_job[slot - 2];
    unsigned t = 0;
    if (*tok) {
        if (busy_job) *busy_job = *job;
    } else {
        t = ++st->gen ? st->gen : ++st->gen;
        *tok = t;
        *job = 0;
        if (slot == 0) snprintf(st->excl_kind, sizeof st->excl_kind, "%s", kind);
    }
    pthread_mutex_unlock(&st->mu);
    return t;
}

void st_slot_set_job(st_state *st, int slot, unsigned token, long long job) {
    pthread_mutex_lock(&st->mu);
    unsigned *tok = slot == 0 ? &st->excl_token : slot == 1 ? &st->runner_token : &st->probe_token[slot - 2];
    long long *j = slot == 0 ? &st->excl_job : slot == 1 ? &st->runner_job : &st->probe_job[slot - 2];
    if (*tok == token) *j = job;
    pthread_mutex_unlock(&st->mu);
}

void st_slot_release(st_state *st, int slot, unsigned token) {
    pthread_mutex_lock(&st->mu);
    unsigned *tok = slot == 0 ? &st->excl_token : slot == 1 ? &st->runner_token : &st->probe_token[slot - 2];
    if (*tok == token) {
        *tok = 0;
        if (slot == 0) st->excl_kind[0] = 0;
    }
    pthread_mutex_unlock(&st->mu);
}

void st_jobarg_destroy(void *p) {
    st_jobarg *ja = p;
    if (!ja) return;
    st_slot_release(ja->st, ja->slot, ja->token);
    free(ja);
}

int st_cancelled_cb(void *job) { return job && ok_job_cancelled((ok_job *)job); }

/* ---- temp directory (API.md 8.5) ------------------------------------------------------------ */

int storage_temp_dir(app *a, char *out, size_t cap) {
    st_state *st = st_get(a);
    if (!st || !cap) return -1;
    pthread_mutex_lock(&st->mu);
    int ok = st->root[0] != 0;
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s", st->root);
    pthread_mutex_unlock(&st->mu);
    if (!ok) return -1;
    pthread_mutex_lock(&a->mu);
    char *conf = st_setting_locked(a->db, "native.temp_dir");
    pthread_mutex_unlock(&a->mu);
    int r = snprintf(out, cap, "%s", conf ? conf : "") < 0;
    if (!conf || !*conf) r = (size_t)snprintf(out, cap, "%s/temp", root) >= cap;
    free(conf);
    return r ? -1 : 0;
}

/* ---- previews and rebuild (fail closed) ---------------------------------------------------- */

static int h_previews_warm(st_state *st, const ok_request *req, ok_response *res) {
    (void)st;
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {"ids", NULL};
    const char *bad = NULL;
    const sj *ids = sj_get(b, "ids");
    int rc;
    if (!sj_has_only(b, keys, &bad)) rc = st_bad(res, bad, "unknown field");
    else if (!ids || ids->t != SJ_ARR || ids->n > 64) rc = st_bad(res, "ids", "ids must be a list of at most 64 asset ids");
    else {
        rc = 1;
        for (size_t i = 0; i < ids->n; i++)
            if (ids->v[i].t != SJ_NUM || !ids->v[i].is_int || ids->v[i].i <= 0) { rc = st_bad(res, "ids", "ids must be positive integers"); break; }
        /* The previews root cannot be configured in the native port, so warming is the documented
         * safe no-op for an unset previews root (API.md 8.9): nothing is read or rendered. */
        if (rc == 1) rc = app_json(res, 200, "{\"ok\":true}") < 0 ? -1 : 0;
    }
    sj_free(b);
    return rc;
}

static int h_previews_build(st_state *st, const ok_request *req, ok_response *res) {
    (void)st;
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {NULL};
    const char *bad = NULL;
    int rc = !sj_has_only(b, keys, &bad) ? st_bad(res, bad, "unknown field")
             : st_err(res, 503, "root_offline", "the previews root is not configured (not supported by the native storage engine)",
                      "\"root\":\"previews\"");
    sj_free(b);
    return rc;
}

static int h_rebuild(st_state *st, const ok_request *req, ok_response *res) {
    (void)st;
    (void)req;
    return st_err(res, 501, "not_implemented",
                  "catalog rebuild is not implemented by the native storage engine; nothing was read or written",
                  "\"owner\":\"C4\"");
}

/* ---- dispatch ------------------------------------------------------------------------------ */

typedef int (*st_handler)(st_state *, const ok_request *, ok_response *);
static const struct {
    const char *method, *path;
    st_handler fn;
    int needs_library;
} routes[] = {
    {"GET", "/api/storage/roots", st_h_roots_get, 0},
    {"PUT", "/api/storage/roots", st_h_roots_put, 0},
    {"POST", "/api/storage/roots/probe", st_h_roots_probe, 1},
    {"GET", "/api/storage/plan", st_h_plan, 1},
    {"GET", "/api/storage/plan/items", st_h_plan_items, 1},
    {"POST", "/api/storage/apply", st_h_apply, 1},
    {"GET", "/api/storage/ops", st_h_ops, 1},
    {"POST", "/api/storage/ops/retry", st_h_ops_retry, 1},
    {"GET", "/api/storage/cache", st_h_cache_get, 0},
    {"POST", "/api/storage/cache/evict", st_h_cache_evict, 1},
    {"POST", "/api/storage/previews/warm", h_previews_warm, 1},
    {"POST", "/api/storage/previews/build", h_previews_build, 1},
    {"GET", "/api/storage/temp", st_h_temp_get, 0},
    {"PUT", "/api/storage/temp", st_h_temp_put, 0},
    {"POST", "/api/storage/verify", st_h_verify, 1},
    {"POST", "/api/storage/trash/empty", st_h_trash_empty, 1},
    {"POST", "/api/storage/rebuild", h_rebuild, 0},
    {"POST", "/api/storage/rebuild/install", h_rebuild, 0},
};

int storage_handle(app *a, const ok_request *req, ok_response *res) {
    const char *path = ok_req_path(req), *method = ok_req_method(req);
    if (!path || strncmp(path, "/api/storage/", 13)) return 1;
    int found = -1, path_known = 0;
    for (size_t i = 0; i < OK_COUNTOF(routes); i++) {
        if (strcmp(routes[i].path, path)) continue;
        path_known = 1;
        if (!strcmp(routes[i].method, method) || (!strcmp(method, "HEAD") && !strcmp(routes[i].method, "GET"))) {
            found = (int)i;
            break;
        }
    }
    if (!path_known) return 1;
    if (found < 0) return st_err(res, 405, "method_not_allowed", "method not allowed for this path", NULL);
    st_state *st = st_get(a);
    if (!st) return st_internal(res, "no storage state");
    if (routes[found].fn != h_rebuild && st_ready(st, res)) return 0;
    if (routes[found].needs_library) {
        pthread_mutex_lock(&a->mu);
        int lib = st_has_library_locked(a->db);
        pthread_mutex_unlock(&a->mu);
        if (!lib)
            return st_err(res, 409, "no_library", "there is no library yet: set the storage roots or restore a backup", NULL);
    }
    return routes[found].fn(st, req, res);
}

/* ---- recovery ------------------------------------------------------------------------------ */

static const char *const required_tables[] = {"assets", "ops", "batches", "settings", "cache_entries",
                                              "verify_runs", "verify_findings", "folders", "asset_keywords",
                                              "keywords", NULL};

/* Removes this engine's staging leftovers (ROOT/cache/tmp/st-*): a crash between create and
 * rename leaves them; nothing else in cache/tmp is touched. */
static int rm_staging(const char *rel, int64_t size, time_t mtime, void *user) {
    (void)size;
    (void)mtime;
    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    if (!strncmp(base, "st-", 3)) st_remove(*(int *)user, rel);
    return 0;
}

int storage_recover(app *a) {
    st_state *st = st_get(a);
    if (!st) return -1;
    char why[320] = "";
    char canon[PATH_MAX];
    int fd = -1;
    if (!a->root || a->root[0] != '/' || !realpath(a->root, canon) || strcmp(canon, a->root)) {
        snprintf(why, sizeof why, "the library root is not a canonical absolute path without symbolic links");
    } else if ((fd = st_open_abs_dir(a->root)) < 0) {
        snprintf(why, sizeof why, "cannot open the library root: %s", st_strerror(fd));
        fd = -1;
    } else if (!a->db) {
        snprintf(why, sizeof why, "no catalog is open");
    } else {
        pthread_mutex_lock(&a->mu);
        for (int i = 0; required_tables[i]; i++) {
            sqlite3_stmt *s = NULL;
            int have = 0;
            if (sqlite3_prepare_v2(a->db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?", -1, &s, NULL) == SQLITE_OK) {
                sqlite3_bind_text(s, 1, required_tables[i], -1, SQLITE_STATIC);
                have = sqlite3_step(s) == SQLITE_ROW;
            }
            sqlite3_finalize(s);
            if (!have) { snprintf(why, sizeof why, "the catalog has no %s table", required_tables[i]); break; }
        }
        pthread_mutex_unlock(&a->mu);
    }
    pthread_mutex_lock(&st->mu);
    if (st->rootfd >= 0) close(st->rootfd);
    st->rootfd = why[0] ? -1 : fd;
    if (why[0] && fd >= 0) close(fd);
    snprintf(st->root, sizeof st->root, "%s", why[0] ? "" : a->root);
    snprintf(st->unusable, sizeof st->unusable, "%s", why);
    pthread_mutex_unlock(&st->mu);
    if (why[0]) {
        fprintf(stderr, "storage: disabled: %s\n", why);
        return -1;
    }
    int tfd = st_sub_dir(st, "cache/tmp", 0);
    if (tfd >= 0) {
        st_walk(tfd, "", 0, rm_staging, NULL, &tfd);
        close(tfd);
    }
    char msg[256];
    if (st_recover_ops(st, msg, sizeof msg) < 0) {
        pthread_mutex_lock(&st->mu);
        snprintf(st->unusable, sizeof st->unusable, "storage recovery failed: %s", msg);
        pthread_mutex_unlock(&st->mu);
        fprintf(stderr, "storage: recovery failed: %s\n", msg);
        return -1;
    }
    if (msg[0]) fprintf(stderr, "storage: recovery: %s\n", msg);
    if (st_live_runnable(st) > 0) storage_kick(a);
    /* A restore installed this catalog (app.h): its reconcile starts now when both tier roots
     * are online (docs/API.md 9: "the daemon starts it at its next start"); else it waits for
     * a verify of both from Storage. */
    app_reconcile rr;
    pthread_mutex_lock(&a->mu);
    int hold = st_reconcile_locked(a->db, &rr);
    pthread_mutex_unlock(&a->mu);
    if (hold) {
        st_root r[2];
        st_root_load(st, "working", &r[0]);
        st_root_load(st, "picked", &r[1]);
        int online = r[0].state == ST_ONLINE && r[1].state == ST_ONLINE;
        st_root_close(&r[0]);
        st_root_close(&r[1]);
        long long busy = 0, id = 0;
        if (online) {
            static const int both[2] = {1, 1};
            id = st_verify_start(st, "quick", both, &busy);
        }
        if (id > 0) fprintf(stderr, "storage: reconcile after a restore: quick verify of both tier roots started (job %lld)\n", id);
        else fprintf(stderr, "storage: reconcile after a restore: %s; storage actions are held until a complete verify of "
                             "both tier roots finds nothing\n", online ? "the verify could not be started" : "a tier root is not online");
    }
    return 0;
}
