/* dev_db.c - catalog access of the native Develop module: assets, stored edits with revisions
 * and history (internal/catalog/edits.go). The caller holds app.mu for every _locked call. */
#define _POSIX_C_SOURCE 200809L
#include "dev_internal.h"

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *dup_col(sqlite3_stmt *st, int i)
{
    if (sqlite3_column_type(st, i) == SQLITE_NULL) return NULL;
    const unsigned char *t = sqlite3_column_text(st, i);
    int                  n = sqlite3_column_bytes(st, i);
    char                *s = malloc((size_t)n + 1);
    if (s) {
        memcpy(s, t ? (const char *)t : "", (size_t)n);
        s[n] = '\0';
    }
    return s;
}

static void hex32(sqlite3_stmt *st, int i, char out[65])
{
    static const char hx[] = "0123456789abcdef";
    const unsigned char *b = sqlite3_column_blob(st, i);
    out[0]                 = '\0';
    if (!b || sqlite3_column_bytes(st, i) != 32) return;
    for (int k = 0; k < 32; k++) {
        out[2 * k]     = hx[b[k] >> 4];
        out[2 * k + 1] = hx[b[k] & 15];
    }
    out[64] = '\0';
}

void dv_asset_free(dv_asset *x)
{
    free(x->name);
    free(x->file_name);
    free(x->stored_path);
    free(x->captured_at);
    free(x->imported_at);
    free(x->edit_json);
    free(x->edit_updated_at);
    memset(x, 0, sizeof *x);
}

void dv_edit_free(dv_edit *e)
{
    free(e->params);
    free(e->updated_at);
    e->params = e->updated_at = NULL;
}

static int exec(app *a, const char *sql)
{
    return sqlite3_exec(a->db, sql, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

int dv_db_begin(app *a)
{
    return exec(a, "BEGIN IMMEDIATE");
}

int dv_db_commit(app *a)
{
    if (exec(a, "COMMIT") == 0) return 0;
    dv_db_rollback(a);
    return -1;
}

void dv_db_rollback(app *a)
{
    if (!sqlite3_get_autocommit(a->db)) exec(a, "ROLLBACK");
}

int dv_db_asset_locked(app *a, long long id, dv_asset *out)
{
    static const char sql[] =
        "SELECT a.id, a.folder_id, a.edit_rev, a.meta_rev, a.width, a.height, a.orientation, "
        "a.sha256, coalesce(a.file_sha256, a.sha256), a.kind, ifnull(a.develop_reason, ''), a.name, "
        "coalesce(m.name, a.name), a.captured_at, a.imported_at, a.edit_json, a.edit_updated_at, "
        "a.trashed_at IS NOT NULL, coalesce(m.tier, a.tier), coalesce(m.stored_path, a.stored_path, ''), "
        "CASE WHEN a.copy_of IS NOT NULL THEN ifnull(m.import_id, '') ELSE ifnull(a.import_id, '') END, "
        "coalesce(m.size, a.size) "
        "FROM assets a LEFT JOIN assets m ON m.id = a.copy_of WHERE a.id = ?";
    memset(out, 0, sizeof *out);
    if (!a->db) return -1;
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(a->db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_int64(st, 1, id);
    int rc = sqlite3_step(st);
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(st);
        return 1;
    }
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(st);
        return -1;
    }
    out->id          = sqlite3_column_int64(st, 0);
    out->folder_id   = sqlite3_column_int64(st, 1);
    out->edit_rev    = sqlite3_column_int64(st, 2);
    out->meta_rev    = sqlite3_column_int64(st, 3);
    out->width       = sqlite3_column_int64(st, 4);
    out->height      = sqlite3_column_int64(st, 5);
    out->orientation = sqlite3_column_int(st, 6);
    hex32(st, 7, out->sha);
    hex32(st, 8, out->file_sha);
    snprintf(out->kind, sizeof out->kind, "%s", (const char *)sqlite3_column_text(st, 9));
    snprintf(out->reason, sizeof out->reason, "%s", (const char *)sqlite3_column_text(st, 10));
    out->name            = dup_col(st, 11);
    out->file_name       = dup_col(st, 12);
    out->captured_at     = dup_col(st, 13);
    out->imported_at     = dup_col(st, 14);
    out->edit_json       = dup_col(st, 15);
    out->edit_updated_at = dup_col(st, 16);
    out->trashed         = sqlite3_column_int(st, 17);
    const char *tier     = (const char *)sqlite3_column_text(st, 18);
    snprintf(out->tier, sizeof out->tier, "%s", tier ? tier : "");
    out->stored_path     = dup_col(st, 19);
    const char *imp      = (const char *)sqlite3_column_text(st, 20);
    if (imp && strlen(imp) < sizeof out->import_id) snprintf(out->import_id, sizeof out->import_id, "%s", imp);
    out->size            = sqlite3_column_int64(st, 21);
    sqlite3_finalize(st);
    if (!out->name || !out->file_name || !out->captured_at || !out->imported_at || !out->stored_path) {
        dv_asset_free(out);
        return -1;
    }
    return 0;
}

int dv_db_asset(app *a, long long id, dv_asset *out)
{
    pthread_mutex_lock(&a->mu);
    int rc = dv_db_asset_locked(a, id, out);
    pthread_mutex_unlock(&a->mu);
    return rc;
}

int dv_db_get_edit_locked(app *a, long long id, dv_edit *out)
{
    memset(out, 0, sizeof *out);
    out->id = id;
    if (!a->db) return -1;
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(a->db,
                           "SELECT edit_rev, meta_rev, edit_json, edit_updated_at FROM assets WHERE id = ?",
                           -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_int64(st, 1, id);
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        out->edit_rev = sqlite3_column_int64(st, 0);
        out->meta_rev = sqlite3_column_int64(st, 1);
        out->params   = dup_col(st, 2);
        if (out->params) out->updated_at = dup_col(st, 3);
        rc = 0;
    } else {
        rc = rc == SQLITE_DONE ? 1 : -1;
    }
    sqlite3_finalize(st);
    return rc;
}

int dv_db_put_edit_locked(app *a, long long id, const char *params, const long long *base_rev,
                          const char *label, dv_edit *out, int *changed)
{
    *changed = 0;
    if (!label || !*label) label = "Edit";
    long runes = dj_utf8_count(label, strlen(label));
    if (runes < 0 || runes > 60) return DV_PUT_LABEL;
    int rc = dv_db_get_edit_locked(a, id, out);
    if (rc == 1) return DV_PUT_NOT_FOUND;
    if (rc < 0) return DV_PUT_ERR;
    if (base_rev && *base_rev != out->edit_rev) return DV_PUT_CONFLICT;
    if ((!params && !out->params) || (params && out->params && strcmp(params, out->params) == 0))
        return DV_PUT_OK;
    char now[32];
    dv_now(now);
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(a->db,
                           "UPDATE assets SET edit_json = ?, edit_updated_at = ?, edit_rev = edit_rev + 1, "
                           "meta_rev = meta_rev + 1 WHERE id = ?",
                           -1, &st, NULL) != SQLITE_OK)
        return DV_PUT_ERR;
    if (params) {
        sqlite3_bind_text(st, 1, params, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, now, -1, SQLITE_STATIC);
    }
    sqlite3_bind_int64(st, 3, id);
    rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return DV_PUT_ERR;
    dv_edit_free(out);
    if (dv_db_get_edit_locked(a, id, out) != 0) return DV_PUT_ERR;
    if (sqlite3_prepare_v2(a->db, "INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?,?,?,?,?)",
                           -1, &st, NULL) != SQLITE_OK)
        return DV_PUT_ERR;
    sqlite3_bind_int64(st, 1, id);
    sqlite3_bind_int64(st, 2, out->edit_rev);
    sqlite3_bind_text(st, 3, now, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 4, label, -1, SQLITE_STATIC);
    if (params) sqlite3_bind_text(st, 5, params, -1, SQLITE_STATIC);
    rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return DV_PUT_ERR;
    *changed = 1;
    return DV_PUT_OK;
}
