/* st_internal.h - shared declarations of the native storage engine (storage.c, st_*.c).
 *
 * Layouts (app.h). The engine serves a native root (--root: every directory below ROOT, roots in
 * the catalog settings, confined to ROOT/originals) and an existing Go library (--state: inbox
 * STATE/inbox, cache CACHE, scratch the Go temp choice, roots and settings from config.json,
 * working/picked roots local directories or authorized okdisk:// roots). Directories are reached
 * through st_dir_fd, roots through st_root_load and the st_t_* calls (st_tier.c), settings
 * through st_settings_locked; nothing else differs between the layouts.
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

struct od_client;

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
    int go;                  /* a->layout == APP_LAYOUT_GO (fixed at recovery) */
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
    int runner_kicked;       /* a kick found the runner's slot taken since the runner last looked */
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
    int transfers_per_root;    /* 1..8, default 2 (STORAGE.md 5.1) */
    int watchdog_seconds;      /* 5..600, default 30 */
    long long cap[5];          /* thumbs(unused), previews, embedded, originals, proxies */
    long long inbox_min_free;
} st_settings;
/* The settings (API.md 10) of either layout: native the catalog copy "config", Go config.json
 * (the authority; go_store). The caller holds a->mu (the Go store has its own short lock). */
void st_settings_locked(st_state *st, st_settings *s);

/* ---- roots ---- */
enum { ST_UNSET, ST_ONLINE, ST_OFFLINE, ST_FOREIGN };
typedef struct st_root {
    char role[16];
    char path[PATH_MAX];      /* configured path ("" = unset) */
    int state;
    int fd;                   /* local and ONLINE: the confined directory, else -1 */
    struct od_client *od;     /* okdisk:// and ONLINE (Go layout, authorized endpoint), else NULL */
    int okdisk;               /* the path is an okdisk:// URI */
    char error[256];
    st_marker marker;
    int has_marker;
} st_root;
const char *st_root_state_name(int s);
/* storage.c: st_root_load publishes a `root` event when a root's state, path or error changed
 * since it was last loaded; st_root_since is the time of that change (the daemon's start before
 * any); st_roots_publish loads every role and publishes its event (publishRoots, after PUT). */
time_t st_root_since(const st_root *r);
void st_roots_publish(st_state *st);
int st_role_index(const char *role);   /* 0..3 or -1 */
/* Resolves a path for a role: confinement, open, marker check. Never writes. */
void st_root_resolve(st_state *st, const char *role, const char *path, const char *library_id, st_root *r);
/* Loads the configured root of a role (locks a->mu itself) and resolves it. */
void st_root_load(st_state *st, const char *role, st_root *r);
/* Reads the configured path string of role without any directory or network I/O ("" if unset). */
void st_root_cfg_path(st_state *st, const char *role, char *out, size_t cap);
void st_root_close(st_root *r);
/* Opens the confined ROOT subdirectory (e.g. "inbox", "cache"), creating it when create
 * (native layout only; -EBADF in a Go layout). */
int st_sub_dir(st_state *st, const char *rel, int create);
/* The engine's local directories in either layout: native ROOT/inbox, ROOT/cache, ROOT/temp,
 * ROOT/state; Go STATE/inbox, CACHE, the effective temp directory (st_temp_effective), STATE.
 * create: native creates the directory (as before); Go creates only the default temp directory
 * CACHE/tmp (okphotosd's MkdirAll), never STATE or CACHE themselves. Returns an fd or -errno. */
enum { ST_DIR_INBOX, ST_DIR_CACHE, ST_DIR_TEMP, ST_DIR_STATE };
int st_dir_fd(st_state *st, int which, int create);
/* The absolute path of such a directory (for responses), "" when unknown. */
void st_dir_path(st_state *st, int which, char *out, size_t cap);
/* The effective temp directory (Go: internal/server RefreshTempDir: --temp/OKPHOTOS_TEMP,
 * config.json temp_dir when it is usable, else CACHE/tmp; native: storage_temp_dir). source,
 * configured, fallback (any may be NULL) get the details GET /api/storage/temp reports. */
int st_temp_effective(st_state *st, char *out, size_t cap, char source[16], char *configured, size_t ccap, char *fallback,
                      size_t fcap);

/* config.CheckTempDir: an existing local directory where a file can be created. 0, or -1 + why. */
int st_temp_check(const char *p, char *why, size_t cap);
/* Staging files of the engine at the top of the temp directory (Go layout), removed at start. */
#define ST_STAGING_PREFIX "okphotos-native-st-"

/* ---- tier root handles (st_tier.c): local directory or okdisk:// root ---- */
/* Errors as st_fs.h (negative errno, ST_E_*); od_err mapped as fsx.Classify (st_od_err). An
 * okdisk root is never touched with a->mu or a->tier_mu held (app.h lock order). */
int st_od_err(struct od_client *c, int e);
int st_tier_online(const st_root *r);
int st_tier_remote(const st_root *r); /* an okdisk:// root (network I/O) */
int st_t_mkdirall(const st_root *r, const char *rel);
int st_t_stat(const st_root *r, const char *rel, int64_t *size); /* ST_E_TYPE: not a regular file */
int st_t_is_dir(const st_root *r, const char *rel);              /* 1, 0, or an error */
int st_t_put_fd(const st_root *r, const char *rel, int srcfd, int64_t size, const char *tag, uint8_t sha[32],
                st_cancel_fn cancel, void *cu);
int st_t_put_mem(const st_root *r, const char *rel, const void *buf, size_t n, const char *tag);
/* every byte read once and hashed (okdisk: the download is verified against the server's hash) */
int st_t_fetch(const st_root *r, const char *rel, uint8_t sha[32], int64_t *n, st_cancel_fn cancel, void *cu);
int st_t_fetch_fd(const st_root *r, const char *rel, int outfd, uint8_t sha[32], int64_t *n, st_cancel_fn cancel, void *cu);
/* reads a small file (at most cap - 1 bytes, NUL-terminated; -EFBIG above); okdisk verifies identity and SHA-256 */
int st_t_read_small(const st_root *r, const char *rel, char *buf, size_t cap, size_t *n);
/* verification of a stored copy (fsx.Hash): local reads it, okdisk asks the server's hash */
int st_t_hash(const st_root *r, const char *rel, uint8_t sha[32], int64_t *n, st_cancel_fn cancel, void *cu);
int st_t_open_file(const st_root *r, const char *rel); /* local only; -ENOTSUP over OKDisk */
int st_t_rename(const st_root *r, const char *from, const char *to);
int st_t_remove(const st_root *r, const char *rel);
int st_t_rmdir_empty(const st_root *r, const char *rel);
int st_t_walk(const st_root *r, const char *rel, int skip_marker, st_walk_fn fn, st_walk_fn bad, void *user);
int st_t_free_space(const st_root *r, int64_t *free_bytes); /* -ENOTSUP over OKDisk */

/* ---- cache layout (STORAGE.md 4) ---- */
void st_ext_of(const char *name, char out[17]); /* storage.OriginalExt */
void st_cache_rel(const char *kind, const char *shahex, const char *ext, char *out, size_t cap); /* "originals/ab/cd/<sha>.<ext>" */
/* Go layout: evicts least recently used originals (file mtime) from CACHE until the kind is at
 * or below cap, never one a live promote/demote/restore still copies from (Go's pins) nor keep
 * (a file name); evicted assets get local_state 'none'. Bytes freed, or -1. */
long long st_cache_trim_originals(st_state *st, long long cap, const char *keep);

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
/* st_ops.c, at start after st_recover_ops: a storage_apply job with refs {"batch_id"} for each
 * batch that is not closed, one after the other (storageapi followBatches). */
void st_follow_batches(st_state *st);
/* st_cache.c: the `cache` event (storageapi publishCache) with the body of GET /api/storage/cache;
 * storage_publish_cache is it for other modules (PUT /api/settings). Without locks held. */
void st_publish_cache(st_state *st);
void storage_publish_cache(app *a);
/* st_ops.c: the `plan` event if the sync plan changed (storage PlanChanged), e.g. after settings. */
void storage_publish_plan(app *a);
int st_live_runnable(st_state *st);
#ifdef APP_TEST_HOOKS
void st_test_runner_point(const char *point); /* st_ops.c: OKPHOTOS_TEST_RUNNER_TRACE */
#endif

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
/* the catalog rebuild (st_rebuild.c, st_rebuild.h) */
int st_h_rebuild(st_state *st, const ok_request *req, ok_response *res);
int st_h_rebuild_install(st_state *st, const ok_request *req, ok_response *res);
int st_h_rebuild_status(st_state *st, const ok_request *req, ok_response *res); /* Go layout: GET */
/* The place below ROOT a root path of role may have (tier roots: ROOT/originals/<sub>, backup:
 * ROOT/backup[/...]): the relative path, or NULL with why ("not_absolute", "outside_root"...). */
const char *st_root_confined_rel(st_state *st, const char *role, const char *path, char *why, size_t cap);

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
    int follow;             /* storage_apply of a batch left unfinished (st_follow_batches) */
} st_jobarg;
/* Reserves a slot; returns token or 0 when busy (busy_job gets the running job id). */
unsigned st_slot_take(st_state *st, int slot, const char *kind, long long *busy_job);
void st_slot_set_job(st_state *st, int slot, unsigned token, long long job);
void st_slot_release(st_state *st, int slot, unsigned token);
/* The wake-up of the runner (slot 1). A kick that finds the slot taken is recorded under st->mu
 * (st_slot_take), and the runner gives the slot up only here, under the same lock, after a look
 * that found nothing to run: 1 when a kick came since its last look (it must look again; the
 * record is cleared), 0 when the slot is free from now on (the next kick starts a new runner,
 * also while this one's job is still ending). So an operation committed before a kick is always
 * seen: by a look that starts after the kick, or by a new runner. */
int st_runner_idle(st_state *st, unsigned token);
void st_jobarg_destroy(void *p);
int st_cancelled_cb(void *job);

#endif
