/* st_internal.h - shared declarations of the native storage engine (storage.c, st_*.c).
 *
 * Locking: a->mu guards every use of a->db (never held during root I/O); st_state.mu guards
 * the in-process fields of st_state; st_state.exec serialises the executors (one thread runs
 * operations at a time, as one storage_apply batch at a time in docs/STORAGE.md 7.4).
 * Order: exec, then a->mu, then st_state.mu. Nothing here is called with a->mu held unless
 * its name ends in _locked. */
#ifndef ST_INTERNAL_H
#define ST_INTERNAL_H

#include "app.h"
#include "st_fs.h"
#include "st_util.h"

#include <limits.h>
#include <stdint.h>

/* entry points (also declared by the app) */
int storage_handle(app *a, const ok_request *req, ok_response *res);
int storage_recover(app *a);
/* extra entry points other modules may use (see the hand-off report) */
long long storage_kick(app *a);
int storage_queue_store_locked(app *a, long long asset_id);
int storage_temp_dir(app *a, char *out, size_t cap);

#define ST_ROLES 4 /* working, picked, backup, previews */
extern const char *const st_roles[ST_ROLES];

typedef struct st_state {
    app *a;
    pthread_mutex_t mu;      /* the fields below */
    pthread_mutex_t exec;    /* one executor at a time */
    int rootfd;              /* ROOT, opened confined at recovery; -1 when unusable */
    char root[PATH_MAX];     /* canonical ROOT */
    char unusable[320];      /* why storage refuses to work ("" = usable) */
    unsigned gen;            /* job tokens */
    unsigned excl_token;     /* storage_apply, storage_verify, trash_empty */
    long long excl_job;
    char excl_kind[24];
    unsigned runner_token;   /* background executor for store/retry/blocked operations */
    long long runner_job;
    unsigned probe_token[3];  /* working, picked, backup */
    long long probe_job[3];
    long long current_batch;
} st_state;

st_state *st_get(app *a);
int st_ready(st_state *st, ok_response *res); /* 0 usable; else answers 503 and returns 1 */

/* ---- responses ---- */
int st_err(ok_response *res, int status, const char *code, const char *msg, const char *extra);
int st_bad(ok_response *res, const char *param, const char *msg);
int st_internal(ok_response *res, const char *what);
int st_send(ok_response *res, int status, sb *b); /* frees b */
int st_body(const ok_request *req, ok_response *res, sj **out); /* 0 ok; else answered */
int st_check_query(const ok_request *req, ok_response *res, const char *const *allowed); /* 0 ok */
void st_job_id(long long id, char out[32]);

/* ---- database (callers hold a->mu) ---- */
int st_exec_locked(sqlite3 *db, const char *sql);
int st_begin_locked(sqlite3 *db);
int st_commit_locked(sqlite3 *db);
void st_rollback_locked(sqlite3 *db);
long long st_scalar_locked(sqlite3 *db, const char *sql, long long arg, int *ok);
char *st_setting_locked(sqlite3 *db, const char *key);               /* malloc'd or NULL */
int st_setting_put_locked(sqlite3 *db, const char *key, const char *value); /* NULL deletes */
int st_has_library_locked(sqlite3 *db);
/* The restore reconcile (app.h): 1 while it holds storage actions (also when the flag cannot
 * be read), else 0; r gets the record. st_reconcile_held answers 409 reconcile_needed. */
int st_reconcile_locked(sqlite3 *db, app_reconcile *r);
int st_reconcile_held(ok_response *res, const char *what);
/* verify (st_verify.c): starts a verify; the job id, 0 when a storage job runs (busy set), -1 */
long long st_verify_start(st_state *st, const char *depth, const int sel[2], long long *busy);
char *st_dup(const char *s);
char *st_col_dup(sqlite3_stmt *s, int i);

/* settings object (API.md 10) as far as storage reads it */
typedef struct st_settings {
    char policy[16];
    int auto_demote;
    int verify_size;           /* verify: "size" */
    long long cap[5];          /* thumbs(unused), previews, embedded, originals, proxies */
    long long inbox_min_free;
} st_settings;
void st_settings_locked(sqlite3 *db, st_settings *s);

/* ---- roots ---- */
enum { ST_UNSET, ST_ONLINE, ST_OFFLINE, ST_FOREIGN };
typedef struct st_root {
    char role[16];
    char path[PATH_MAX];      /* configured path ("" = unset) */
    int state;
    int fd;                   /* open when ONLINE, else -1 */
    char error[160];
    st_marker marker;
    int has_marker;
} st_root;
const char *st_root_state_name(int s);
int st_role_index(const char *role);   /* 0..3 or -1 */
/* Resolves a path for a role: confinement, open, marker check. Never writes. */
void st_root_resolve(st_state *st, const char *role, const char *path, const char *library_id, st_root *r);
/* Loads the configured root of a role (locks a->mu itself) and resolves it. */
void st_root_load(st_state *st, const char *role, st_root *r);
void st_root_close(st_root *r);
/* Opens the confined ROOT subdirectory (e.g. "inbox", "cache"), creating it when create. */
int st_sub_dir(st_state *st, const char *rel, int create);

/* ---- cache layout (STORAGE.md 4) ---- */
void st_ext_of(const char *name, char out[16]);
void st_cache_rel(const char *kind, const char *shahex, const char *ext, char *out, size_t cap); /* "originals/ab/cd/<sha>.<ext>" */

/* ---- assets ---- */
typedef struct st_asset {
    long long id, size, meta_rev, sidecar_rev_stored, edit_rev, copy_of, live_ops;
    uint8_t sha[32];
    char shahex[65];
    char tier[16], want_tier[16], flag[8], label[8], local_state[8], kind[8];
    int rating, damaged, has_keywords;
    char *name, *stored_path, *want_path, *trashed_at, *edit_json, *import_id;
    char *captured_at, *captured_offset, *imported_at;
} st_asset;
int st_asset_load_locked(sqlite3 *db, long long id, st_asset *a); /* 0, 1 = no row, -1 */
void st_asset_free(st_asset *a);
int st_asset_meta_default(const st_asset *a);
const char *st_asset_plan_kind(const st_asset *a);
char *st_sidecar_json_locked(sqlite3 *db, const st_asset *a, time_t now); /* NULL when default */
int st_asset_delete_locked(sqlite3 *db, long long id);

/* ---- plans, apply, operations (st_ops.c) ---- */
int st_h_plan(st_state *st, const ok_request *req, ok_response *res);
int st_h_plan_items(st_state *st, const ok_request *req, ok_response *res);
int st_h_apply(st_state *st, const ok_request *req, ok_response *res);
int st_h_ops(st_state *st, const ok_request *req, ok_response *res);
int st_h_ops_retry(st_state *st, const ok_request *req, ok_response *res);
int st_h_trash_empty(st_state *st, const ok_request *req, ok_response *res);
int st_recover_ops(st_state *st, char *msg, size_t cap);
int st_live_runnable(st_state *st);

/* ---- verify (st_verify.c) ---- */
int st_h_verify(st_state *st, const ok_request *req, ok_response *res);
/* repair plan support for st_ops.c */
typedef struct st_item {
    long long asset_id; /* 0 = none */
    long long seq;      /* paging cursor: asset id (sync) or finding seq (repair) */
    char sha[65];
    char *name;
    char kind[24];
    long long size;
    char src_root[16], dst_root[16];
    char *src, *dst;
    int held, blocked;
    char finding[24];
    char *detail;
} st_item;
void st_items_free(st_item *it, size_t n);
/* Loads a stored repair plan: 0 ok, 1 unknown or stale. items exclude applied kinds. */
int st_repair_load_locked(sqlite3 *db, const char *plan_id, char applied[128], st_item **items, size_t *n,
                          char roles[32], char computed_at[32]);
int st_repair_mark_applied_locked(sqlite3 *db, const char *plan_id, const char *kinds_json);

/* ---- roots, cache, temp, previews, rebuild (storage.c / st_roots.c / st_cache.c) ---- */
int st_h_roots_get(st_state *st, const ok_request *req, ok_response *res);
int st_h_roots_put(st_state *st, const ok_request *req, ok_response *res);
int st_h_roots_probe(st_state *st, const ok_request *req, ok_response *res);
int st_h_cache_get(st_state *st, const ok_request *req, ok_response *res);
int st_h_cache_evict(st_state *st, const ok_request *req, ok_response *res);
int st_h_temp_get(st_state *st, const ok_request *req, ok_response *res);
int st_h_temp_put(st_state *st, const ok_request *req, ok_response *res);

/* ---- jobs ---- */
typedef struct st_jobarg {
    st_state *st;
    unsigned token;
    int slot;               /* 0 excl, 1 runner, 2..4 probe working/picked/backup */
    long long batch_id;
    long long run_id;
    char role[16];
    char depth[8];
    char roles[32];
} st_jobarg;
/* Reserves a slot; returns token or 0 when busy (busy_job gets the running job id). */
unsigned st_slot_take(st_state *st, int slot, const char *kind, long long *busy_job);
void st_slot_set_job(st_state *st, int slot, unsigned token, long long job);
void st_slot_release(st_state *st, int slot, unsigned token);
void st_jobarg_destroy(void *p);
int st_cancelled_cb(void *job);

#endif
