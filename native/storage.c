/* storage.c - native storage engine: endpoint dispatch (docs/API.md 8, internal/server/routes.go
 * "Storage (C4)"), startup recovery, and the helpers every st_*.c file shares.
 *
 * A native root (--root): everything works only inside the app ROOT, a canonical, symlink-free
 * directory:
 *   ROOT/state/catalog/okphotos.db   the catalog (a->db), the only memory of the engine
 *   ROOT/originals/<dir>             tier roots (working, picked), each with .okphotos/root.json
 *   ROOT/backup[/<dir>]              the backup root (marker only; backups are another module)
 *   ROOT/inbox/<import_id>/<sha>.<ext>   imported originals not yet stored
 *   ROOT/cache/<kind>/ab/cd/...      SSD cache; ROOT/cache/tmp/st-* staging
 *   ROOT/temp                        default temporary directory
 * Paths outside these trees are refused (fail closed), never followed through symlinks.
 *
 * An existing Go library (--state, app.h "Layouts"; storage_go_layout): the same engine on
 * okphotosd's directories, served in place:
 *   STATE/catalog/okphotos.db        the catalog
 *   STATE/inbox/<import_id>/<sha>.<ext>  imported originals not yet stored
 *   CACHE/<kind>/ab/cd/...           SSD cache (same entries; no cache_entries rows: okphotosd
 *                                    keeps its index in memory, disk is the truth)
 *   <temp>/st-*                      staging (the Go temp choice; CACHE/tmp is created when it
 *                                    is the default, as okphotosd does)
 *   working, picked                  config.json roots: local directories, or okdisk:// roots of
 *                                    an endpoint the operator authorized (--okdisk), st_tier.c
 * Roots and settings come from config.json (go_config.h), never from catalog settings; the
 * roots endpoints are go_api.c's; previews endpoints belong to the backup module there. The
 * catalog rebuild (st_rebuild*.c) is served there too, also before the library exists. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "st_internal.h"
#include "go_config.h"
#include "od_client.h"
#include "wire_events.h"
#include "wire_jobs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <sys/mount.h>
#else
#include <sys/statfs.h>
#endif
#include <dirent.h>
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
            s->go = a->layout == APP_LAYOUT_GO;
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
        app_body_error(res, errno); /* Go's DecodeJSONBody codes and messages */
        return -1;
    }
    sj *v = sj_parse(raw ? raw : "", raw ? strlen(raw) : 0);
    free(raw);
    if (!v || v->t != SJ_OBJ) {
        sj_free(v);
        st_err(res, 400, "invalid_json", "request body is not valid JSON", NULL);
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

void st_settings_locked(st_state *st, st_settings *s) {
    memset(s, 0, sizeof *s);
    strcpy(s->policy, "manual");
    s->transfers_per_root = 2;
    s->watchdog_seconds = 30;
    s->cap[1] = 1000000000LL; /* previews */
    s->cap[4] = 1000000000LL; /* proxies */
    s->inbox_min_free = 20000000000LL;
    if (st->go) {
        /* config.json is the authority (go_config.h); the catalog copy is only a mirror */
        go_file *f = st->a->go ? malloc(sizeof *f) : NULL;
        if (!f) return;
        go_store_get(st->a->go, f);
        snprintf(s->policy, sizeof s->policy, "%s", f->s.apply_policy);
        s->auto_demote = f->s.auto_demote;
        s->verify_size = !strcmp(f->s.verify, "size");
        if (f->s.transfers_per_root >= 1 && f->s.transfers_per_root <= 8)
            s->transfers_per_root = (int)f->s.transfers_per_root;
        if (f->s.watchdog_seconds >= 5 && f->s.watchdog_seconds <= 600)
            s->watchdog_seconds = (int)f->s.watchdog_seconds;
        s->cap[1] = f->s.previews_cap;
        s->cap[2] = f->s.embedded_cap;
        s->cap[3] = f->s.originals_cap;
        s->cap[4] = f->s.proxies_cap;
        s->inbox_min_free = f->s.inbox_min_free;
        free(f);
        return;
    }
    char *raw = st_setting_locked(st->a->db, "config");
    sj *v = raw ? sj_parse(raw, strlen(raw)) : NULL;
    free(raw);
    if (!v) return;
    const sj *ap = sj_get(sj_get(v, "apply"), "policy");
    if (ap && ap->t == SJ_STR && strlen(ap->s) < sizeof s->policy) strcpy(s->policy, ap->s);
    const sj *ad = sj_get(v, "auto_demote");
    if (ad && ad->t == SJ_BOOL) s->auto_demote = ad->b;
    const sj *vf = sj_get(v, "verify");
    if (vf && vf->t == SJ_STR && !strcmp(vf->s, "size")) s->verify_size = 1;
    const sj *tp = sj_get(v, "transfers_per_root");
    if (tp && tp->t == SJ_NUM && tp->is_int && tp->i >= 1 && tp->i <= 8) s->transfers_per_root = (int)tp->i;
    const sj *wd = sj_get(v, "watchdog_seconds");
    if (wd && wd->t == SJ_NUM && wd->is_int && wd->i >= 5 && wd->i <= 600) s->watchdog_seconds = (int)wd->i;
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

/* sha is the identity of the file (coalesce(file_sha256, sha256), as Go's loadAsset): a re-import of
 * bytes in the trash has another rendition key (sha256) but the same file hash. */
#define ASSET_COLS "id, coalesce(file_sha256, sha256), size, kind, name, tier, stored_path, want_tier, want_path, trashed_at, " \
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

/* storage.OriginalExt: the extension of name (filepath.Ext), lowercased, without the dot; "bin"
 * when there is none or it is not [a-z0-9]{1,16}. */
void st_ext_of(const char *name, char out[17]) {
    const char *dot = strrchr(name, '.');
    size_t n = dot ? strlen(dot + 1) : 0;
    if (!dot || n == 0 || n > 16) { strcpy(out, "bin"); return; }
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
    if (st->go) return -EBADF; /* no ROOT: st_dir_fd */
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
static const char *confined_rel_(st_state *st, const char *role, const char *path, char *why, size_t cap);
const char *st_root_confined_rel(st_state *st, const char *role, const char *path, char *why, size_t cap) {
    return path ? confined_rel_(st, role, path, why, cap) : NULL;
}

static const char *confined_rel_(st_state *st, const char *role, const char *path, char *why, size_t cap) {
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
    const char *rel = confined_rel_(st, role, path, why, sizeof why);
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

/* Go layout: the config.json root of role, checked live (app_root_get: a local directory by its
 * marker, an authorized okdisk:// root by its marker over OKDisk, anything else offline and
 * never contacted). An online local root is opened confined; an online okdisk root gets its
 * own OKDisk client with this library's identity (every call is guarded by the server). */
static void go_root_load(st_state *st, const char *role, st_root *r) {
    memset(r, 0, sizeof *r);
    r->fd = -1;
    snprintf(r->role, sizeof r->role, "%s", role);
    app_root ar;
    if (app_root_get(st->a, role, &ar) != 0) {
        r->state = ST_OFFLINE;
        snprintf(r->error, sizeof r->error, "the root cannot be read");
        return;
    }
    snprintf(r->path, sizeof r->path, "%s", ar.path);
    r->okdisk = ar.okdisk;
    snprintf(r->error, sizeof r->error, "%s", ar.why);
    r->state = ar.state == APP_ROOT_UNSET ? ST_UNSET : ar.state == APP_ROOT_ONLINE ? ST_ONLINE
             : ar.state == APP_ROOT_FOREIGN ? ST_FOREIGN : ST_OFFLINE;
    r->has_marker = ar.state == APP_ROOT_ONLINE || ar.state == APP_ROOT_FOREIGN;
    if (r->state != ST_ONLINE) return;
    if (ar.okdisk) {
        char err[200];
        r->od = app_root_okdisk(st->a, role, err, sizeof err);
        if (!r->od) {
            r->state = ST_OFFLINE;
            snprintf(r->error, sizeof r->error, "%s", err[0] ? err : "the okdisk root cannot be opened");
        }
        return;
    }
    int fd = st_open_abs_dir(ar.dir);
    if (fd < 0) {
        r->state = ST_OFFLINE;
        snprintf(r->error, sizeof r->error, "cannot open the folder: %s", st_strerror(fd));
        return;
    }
    r->fd = fd;
}

/* ---- root events (storageapi monitor, publishRoots) ---------------------------------------- */

/* The state of each root as last observed (st_root_load): a change is published as a `root`
 * event with the time it was seen (fsx State.Since); the first observation is not a change, its
 * since is the daemon's start (storageapi s.started). */
static pthread_mutex_t g_obs_mu = PTHREAD_MUTEX_INITIALIZER;
static time_t g_obs_start;
static struct { int seen, state; time_t since; char path[PATH_MAX]; char error[256]; } g_obs[ST_ROLES];

static void root_observed(const st_root *r, int force) {
    int i = st_role_index(r->role);
    if (i < 0) return;
    char path[PATH_MAX], error[256];
    pthread_mutex_lock(&g_obs_mu);
    time_t now = time(NULL);
    if (!g_obs_start) g_obs_start = now;
    const char *err = r->path[0] ? r->error : ""; /* rootEvent: no path, no error */
    int changed = !g_obs[i].seen || g_obs[i].state != r->state || strcmp(g_obs[i].path, r->path) || strcmp(g_obs[i].error, err);
    int publish = force || (g_obs[i].seen && changed);
    if (changed) {
        g_obs[i].since = g_obs[i].seen ? now : g_obs_start;
        g_obs[i].seen = 1;
        g_obs[i].state = r->state;
        snprintf(g_obs[i].path, sizeof g_obs[i].path, "%s", r->path);
        snprintf(g_obs[i].error, sizeof g_obs[i].error, "%s", err);
    }
    time_t since = g_obs[i].since;
    int state = g_obs[i].state;
    memcpy(path, g_obs[i].path, sizeof path);
    memcpy(error, g_obs[i].error, sizeof error);
    pthread_mutex_unlock(&g_obs_mu);
    if (publish)
        wire_ev_root(r->role, path[0] ? path : NULL, path[0] ? st_root_state_name(state) : "unset", since, error[0] ? error : NULL);
}

time_t st_root_since(const st_root *r) {
    int i = st_role_index(r->role);
    pthread_mutex_lock(&g_obs_mu);
    if (!g_obs_start) g_obs_start = time(NULL);
    time_t t = i >= 0 && g_obs[i].seen ? g_obs[i].since : g_obs_start;
    pthread_mutex_unlock(&g_obs_mu);
    return t;
}

static void root_load(st_state *st, const char *role, st_root *r);

void st_roots_publish(st_state *st) {
    for (int i = 0; i < ST_ROLES; i++) {
        st_root r;
        root_load(st, st_roles[i], &r);
        root_observed(&r, 1);
        st_root_close(&r);
    }
}

static void root_load(st_state *st, const char *role, st_root *r) {
    if (st->go) {
        go_root_load(st, role, r);
        return;
    }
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

void st_root_load(st_state *st, const char *role, st_root *r) {
    root_load(st, role, r);
    root_observed(r, 0);
}

void st_root_cfg_path(st_state *st, const char *role, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;
    if (st->go) {
        int idx = go_role_index(role);
        if (idx < 0 || !st->a->go) return;
        go_file *f = malloc(sizeof *f);
        if (!f) return;
        go_store_get(st->a->go, f);
        if (f->root_set[idx]) snprintf(out, cap, "%s", f->root[idx]);
        free(f);
        return;
    }
    char key[32];
    snprintf(key, sizeof key, "root.%s", role);
    pthread_mutex_lock(&st->a->mu);
    char *path = st_setting_locked(st->a->db, key);
    pthread_mutex_unlock(&st->a->mu);
    if (path) snprintf(out, cap, "%s", path);
    free(path);
}

void st_root_close(st_root *r) {
    if (r->fd >= 0) close(r->fd);
    r->fd = -1;
    if (r->od) od_close(r->od);
    r->od = NULL;
}

/* ---- local directories of either layout ---------------------------------------------------- */

static const char *const native_dirs[] = {"inbox", "cache", "temp", "state"};

/* The temp directory follows config.json (not --temp / OKPHOTOS_TEMP, fixed at start). */
static int go_temp_follows_config(st_state *st) {
    const char *src = st->a->temp_source ? st->a->temp_source : "";
    return strcmp(src, "cli") && strcmp(src, "env");
}

/* internal/server/config local_linux.go / local_darwin.go: network and user-space filesystems are not local. */
static const char *remote_fs(const char *path) {
#ifdef __APPLE__
    static const char *const remote[] = {
        "nfs", "smbfs", "afpfs", "webdav", "ftp", "macfuse", "osxfuse", "fusefs", "cifs",
    };
    struct statfs sf;
    if (statfs(path, &sf) != 0) return "unreadable";
    for (size_t i = 0; i < sizeof remote / sizeof remote[0]; i++)
        if (strcmp(sf.f_fstypename, remote[i]) == 0) return remote[i];
    if (!(sf.f_flags & MNT_LOCAL)) return "remote";
    return NULL;
#else
    static const struct { unsigned long magic; const char *name; } fs[] = {
        {0x6969, "nfs"},      {0x517B, "smb"},      {0xFF534D42, "cifs"}, {0xFE534D42, "smb2"}, {0x73757245, "coda"},
        {0x5346414F, "afs"},  {0x6B414653, "kafs"}, {0x01021997, "9p"},   {0x65735546, "fuse"}, {0x00C36400, "ceph"},
        {0x564C, "ncp"},      {0x0BD00BD0, "lustre"}, {0x01161970, "gfs2"}, {0x7461636F, "ocfs2"},
    };
    struct statfs sf;
    if (statfs(path, &sf) != 0) return "unreadable";
    for (size_t i = 0; i < sizeof fs / sizeof fs[0]; i++)
        if ((unsigned long)(unsigned int)sf.f_type == fs[i].magic) return fs[i].name;
    return NULL;
#endif
}

int st_temp_check(const char *p, char *why, size_t cap) {
    struct stat sb2;
    if (!p || !p[0]) { snprintf(why, cap, "empty path"); return -1; }
    if (stat(p, &sb2) != 0) {
        if (errno == ENOENT) snprintf(why, cap, "%s does not exist", p);
        else snprintf(why, cap, "cannot access %s: %s", p, strerror(errno));
        return -1;
    }
    if (!S_ISDIR(sb2.st_mode)) { snprintf(why, cap, "%s is not a directory", p); return -1; }
    const char *rf = remote_fs(p);
    if (rf) { snprintf(why, cap, "temp directory must be on a local disk: %s is on %s", p, rf); return -1; }
    char probe[PATH_MAX];
    if (snprintf(probe, sizeof probe, "%s/.tmp-check-XXXXXX", p) >= (int)sizeof probe) { snprintf(why, cap, "path too long"); return -1; }
    int fd = mkostemp(probe, O_CLOEXEC);
    if (fd < 0) { snprintf(why, cap, "%s is not writable: %s", p, strerror(errno)); return -1; }
    close(fd);
    unlink(probe);
    return 0;
}

int st_temp_effective(st_state *st, char *out, size_t cap, char source[16], char *configured, size_t ccap, char *fallback,
                      size_t fcap) {
    if (configured && ccap) configured[0] = 0;
    if (fallback && fcap) fallback[0] = 0;
    if (!st->go) {
        if (source) snprintf(source, 16, "root");
        return storage_temp_dir(st->a, out, cap);
    }
    app *a = st->a;
    char def[PATH_MAX];
    if (snprintf(def, sizeof def, "%s/tmp", a->cache_dir) >= (int)sizeof def) return -1;
    go_file *f = a->go ? malloc(sizeof *f) : NULL;
    int have = 0;
    char *conf = malloc(PATH_MAX);
    if (!conf) { free(f); return -1; }
    conf[0] = 0;
    if (f) {
        go_store_get(a->go, f);
        have = f->temp_set;
        if (have) snprintf(conf, PATH_MAX, "%s", f->temp_dir);
        free(f);
    }
    if (have && configured) snprintf(configured, ccap, "%s", conf);
    const char *eff = def, *src = "default";
    if (!go_temp_follows_config(st)) {
        eff = a->temp_dir;
        src = a->temp_source;
    } else if (have) {
        char why[PATH_MAX + 80];
        if (st_temp_check(conf, why, sizeof why) == 0) {
            eff = conf;
            src = "config";
        } else if (fallback) {
            snprintf(fallback, fcap, "%s", why);
        }
    }
    if (source) snprintf(source, 16, "%s", src);
    int rc = snprintf(out, cap, "%s", eff) >= (int)cap ? -1 : 0;
    free(conf);
    return rc;
}

void st_dir_path(st_state *st, int which, char *out, size_t cap) {
    out[0] = 0;
    if (which < 0 || which > ST_DIR_STATE) return;
    if (st->go) {
        if (which == ST_DIR_TEMP) {
            if (st_temp_effective(st, out, cap, NULL, NULL, 0, NULL, 0) != 0) out[0] = 0;
            return;
        }
        static const app_dir map[] = {APP_DIR_INBOX, APP_DIR_CACHE, APP_DIR_TEMP, APP_DIR_STATE};
        const char *p = app_dir_path(st->a, map[which]);
        snprintf(out, cap, "%s", p ? p : "");
        return;
    }
    pthread_mutex_lock(&st->mu);
    if (st->root[0]) snprintf(out, cap, "%s/%s", st->root, native_dirs[which]);
    pthread_mutex_unlock(&st->mu);
}

int st_dir_fd(st_state *st, int which, int create) {
    if (which < 0 || which > ST_DIR_STATE) return -EINVAL;
    if (!st->go) return st_sub_dir(st, native_dirs[which], create);
    char p[PATH_MAX];
    st_dir_path(st, which, p, sizeof p);
    if (!p[0]) return -ENOENT;
    int fd = st_open_abs_dir(p);
    if (fd == -ENOENT && create && which == ST_DIR_TEMP) {
        /* okphotosd creates its default temp directory CACHE/tmp (RefreshTempDir); nothing else */
        char def[PATH_MAX];
        snprintf(def, sizeof def, "%s/tmp", st->a->cache_dir);
        if (strcmp(def, p)) return fd;
        if (mkdir(p, 0700) != 0 && errno != EEXIST) return -errno;
        fd = st_open_abs_dir(p);
    }
    return fd;
}

/* ---- job slots ----------------------------------------------------------------------------- */

unsigned st_slot_take(st_state *st, int slot, const char *kind, long long *busy_job) {
    pthread_mutex_lock(&st->mu);
    unsigned *tok = slot == 0 ? &st->excl_token : slot == 1 ? &st->runner_token : &st->probe_token[slot - 2];
    long long *job = slot == 0 ? &st->excl_job : slot == 1 ? &st->runner_job : &st->probe_job[slot - 2];
    unsigned t = 0;
    char held[24] = "";
    if (*tok) {
        if (busy_job) *busy_job = *job;
        snprintf(held, sizeof held, "%s", slot == 0 ? st->excl_kind : slot == 1 ? "storage_ops" : "storage_probe");
        /* the runner must look once more before it gives its slot up (st_runner_idle) */
        if (slot == 1) st->runner_kicked = 1;
    } else {
        t = ++st->gen ? st->gen : ++st->gen;
        *tok = t;
        *job = 0;
        if (slot == 1) st->runner_kicked = 0; /* a new runner looks at everything */
        if (slot == 0) snprintf(st->excl_kind, sizeof st->excl_kind, "%s", kind);
    }
    pthread_mutex_unlock(&st->mu);
    /* taken but its job not recorded yet (between the submission and st_slot_set_job): the
     * registry's newest unfinished job of that kind (409 job_running's job_id) */
    if (!t && busy_job && *busy_job <= 0 && held[0]) *busy_job = wire_jobs_unfinished(held);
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
    if (!token) return; /* passed on (follow_next) or given up already (st_runner_idle) */
    pthread_mutex_lock(&st->mu);
    unsigned *tok = slot == 0 ? &st->excl_token : slot == 1 ? &st->runner_token : &st->probe_token[slot - 2];
    if (*tok == token) {
        *tok = 0;
        if (slot == 0) st->excl_kind[0] = 0;
    }
    pthread_mutex_unlock(&st->mu);
}

int st_runner_idle(st_state *st, unsigned token) {
    int again = 0;
    pthread_mutex_lock(&st->mu);
    if (st->runner_token == token) {
        if (st->runner_kicked) {
            st->runner_kicked = 0;
            again = 1;
        } else {
            st->runner_token = 0;
        }
    }
    pthread_mutex_unlock(&st->mu);
    return again;
}

void st_jobarg_destroy(void *p) {
    st_jobarg *ja = p;
    if (!ja) return;
#ifdef APP_TEST_HOOKS
    if (ja->slot == 1) st_test_runner_point("destroy");
#endif
    st_slot_release(ja->st, ja->slot, ja->token);
    free(ja);
}

int st_cancelled_cb(void *job) { return job && ok_job_cancelled((ok_job *)job); }

/* ---- temp directory (API.md 8.5) ------------------------------------------------------------ */

int storage_temp_dir(app *a, char *out, size_t cap) {
    st_state *st = st_get(a);
    if (!st || !cap) return -1;
    if (st->go) return st_temp_effective(st, out, cap, NULL, NULL, 0, NULL, 0);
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

/* ---- previews (fail closed) ---------------------------------------------------- */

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
    {"GET", "/api/storage/rebuild", st_h_rebuild_status, 0},
    {"POST", "/api/storage/rebuild", st_h_rebuild, 0},
    {"POST", "/api/storage/rebuild/install", st_h_rebuild_install, 0},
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
    if (a->layout == APP_LAYOUT_GO) {
        /* A Go library: the roots endpoints are config.json's (go_api.c, asked before every
         * module), the previews endpoints the backup module's; never this module's own. */
        if (!strcmp(path, "/api/storage/roots") || !strcmp(path, "/api/storage/roots/probe") ||
            !strcmp(path, "/api/storage/previews/build") || !strcmp(path, "/api/storage/previews/warm"))
            return 1;
        /* The catalog rebuild (st_rebuild_go.c) needs neither a catalog nor storage's recovery:
         * it is how a library whose catalog is lost comes back (main.c routes it here before
         * the library exists). Its handlers check what they use. */
        if (found >= 0 && (!strcmp(path, "/api/storage/rebuild") || !strcmp(path, "/api/storage/rebuild/install"))) {
            st_state *gst = st_get(a);
            if (!gst) return st_internal(res, "no storage state");
            return routes[found].fn(gst, req, res);
        }
    }
    if (found < 0) return st_err(res, 405, "method_not_allowed", "method not allowed for this path", NULL);
    /* (GET /api/storage/rebuild is the Go layout's only: okphotosd and a native root answer 405) */
    if (routes[found].fn == st_h_rebuild_status) return st_err(res, 405, "method_not_allowed", "method not allowed for this path", NULL);
    st_state *st = st_get(a);
    if (!st) return st_internal(res, "no storage state");
    if (st_ready(st, res)) return 0;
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
    st->go = a->layout == APP_LAYOUT_GO;
    if (st->go) {
        /* An existing Go library (no ROOT): STATE, CACHE and the inbox were checked by go_layout
         * at start; the roots and settings are config.json's (a->go). */
        if (!a->go) snprintf(why, sizeof why, "the library's config.json is not loaded");
        else if (!a->db) snprintf(why, sizeof why, "no catalog is open");
        else if (!a->cache_dir || !a->state_dir || !a->inbox_dir) snprintf(why, sizeof why, "the library directories are unknown");
    } else if (!a->root || a->root[0] != '/' || !realpath(a->root, canon) || strcmp(canon, a->root)) {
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
    snprintf(st->root, sizeof st->root, "%s", why[0] || st->go ? "" : a->root);
    snprintf(st->unusable, sizeof st->unusable, "%s", why);
    pthread_mutex_unlock(&st->mu);
    if (why[0]) {
        fprintf(stderr, "storage: disabled: %s\n", why);
        return -1;
    }
    if (st->go) {
        /* only this engine's own staging files at the top of the temp directory (the temp
         * directory may be a folder of the operator's: nothing else in it is touched) */
        int tfd = st_dir_fd(st, ST_DIR_TEMP, 0);
        if (tfd >= 0) {
            DIR *d = fdopendir(tfd);
            struct dirent *de;
            if (!d) close(tfd);
            while (d && (de = readdir(d)) != NULL)
                if (!strncmp(de->d_name, ST_STAGING_PREFIX, strlen(ST_STAGING_PREFIX)) && de->d_type == DT_REG)
                    st_remove(dirfd(d), de->d_name);
            if (d) closedir(d);
        }
    } else {
        int tfd = st_sub_dir(st, "cache/tmp", 0);
        if (tfd >= 0) {
            st_walk(tfd, "", 0, rm_staging, NULL, &tfd);
            close(tfd);
        }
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
    st_follow_batches(st);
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
const int storage_go_layout = 1; /* app.h "Layouts": this module serves an existing Go library */
