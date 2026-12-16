/* dev_internal.h - shared declarations of the native Develop module (docs/API.md section 6).
 *
 *   develop.c      develop_handle: routing, request decoding, the 18 C3 handlers
 *   dev_json.c     JSON reader and writer
 *   dev_params.c   params canonicalisation (okp_params_*), parameter groups, merging, folding
 *   dev_db.c       catalog access: assets, stored edits and history, presets, export presets
 *   dev_session.c  originals, the base cache, sessions, the worker pool, latest wins
 *   dev_export.c   export options, naming, export presets validation, the export job
 *
 * Locks: app.mu guards the shared catalog connection and is taken around every statement or
 * transaction, never on entry and never while the C core runs. dv_module.mu guards the
 * session, source and base tables; the core never runs under it either. Neither lock is ever
 * taken while the other is held.
 */
#ifndef OKP_NATIVE_DEV_INTERNAL_H
#define OKP_NATIVE_DEV_INTERNAL_H

#include "app.h"
#include "dev_json.h"
#include "okphoto.h"

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

int develop_handle(app *a, const ok_request *req, ok_response *res);

/* ---- responses (develop.c) ----------------------------------------------------------- */

/* {"error": code, "message": msg <extra>}: extra is NULL or members starting with ','. */
int dv_error(ok_response *res, int status, const char *code, const char *msg, const char *extra);
int dv_bad(ok_response *res, const char *param, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
int dv_bad_params(ok_response *res, const okp_err *e);
int dv_internal(ok_response *res);
int dv_not_found_ids(ok_response *res, const long long *ids, size_t n);
/* Sends d as a JSON body (500 internal_error when d ran out of memory). */
int dv_send(const ok_request *req, ok_response *res, int status, ds *d);

/* ---- time and text (dev_params.c) ---------------------------------------------------- */

void   dv_now(char out[32]);            /* "2026-12-10T07:40:07Z" (catalog.FormatTime)      */
double dv_mono(void);                   /* monotonic seconds                                   */
char  *dv_fold(const char *s);          /* catalog.Fold (malloc); NULL on OOM                  */
int    dv_has_control(const char *s);   /* a rune < 0x20 or 0x7f                               */

/* ---- params (dev_params.c) ----------------------------------------------------------- */

/* Parses and re-serialises a params document (okp_params_parse, okp_params_json): canonical
 * (generic defaults omitted) or full. 0, or the okp status with *err filled. */
int dv_params_canon(const char *json, size_t n, int full, char **out, okp_err *err);
/* Parses into a heap okp_params (free with free). NULL with *err on failure. */
okp_params *dv_params_parse(const char *json, size_t n, okp_err *err);

#define DV_GROUPS 10
extern const char *const dv_group_order[DV_GROUPS];
/* groups: a JSON array of names, or ["all"]. Sets mask (bit i = dv_group_order[i]; all ten for
 * "all") and *is_all. -1 when invalid (400 bad_request param "groups"). */
int dv_groups_parse(const dj *groups, unsigned *mask, int *is_all);
/* The groups as the JSON array stored with a preset: ["all"] or names in documented order. */
void dv_groups_json(ds *d, unsigned mask, int is_all);
/* Copies the fields of mask from source over target (both full documents) and returns the
 * canonical result (API.md 6.5; layers are photo-local and never copied). */
int dv_params_merge(const char *target, const char *source, unsigned mask, char **out, okp_err *err);
/* Keeps "v" and the fields of mask of a canonical document, canonical result (presets). */
int dv_params_only(const char *canonical, unsigned mask, char **out, okp_err *err);

/* ---- catalog (dev_db.c) -------------------------------------------------------------- */

typedef struct dv_asset {
    long long id, folder_id, edit_rev, meta_rev, width, height;
    int       orientation;
    char      sha[65];      /* rendition key (assets.sha256)                                   */
    char      file_sha[65]; /* the original's content hash (file_sha256, else sha256)          */
    char      kind[8];
    char      reason[24];   /* develop_reason, "" when developable                             */
    char     *name;         /* the asset's name                                                */
    char     *file_name;    /* the original's name (a virtual copy's master)                   */
    char      tier[16];     /* the original's tier ('', working, picked; the master's)         */
    char     *stored_path;  /* the original's place in its tier root (the master's), or ""     */
    char      import_id[40];/* the original's import (FileImportID: the master's), or ""        */
    long long size;         /* the original's size in bytes (the master's)                     */
    char     *captured_at, *imported_at;
    char     *edit_json;    /* NULL: no stored edit                                            */
    char     *edit_updated_at;
    int       trashed;
} dv_asset;

void dv_asset_free(dv_asset *x);

/* Each takes app.mu itself unless the name ends in _locked. */
int dv_db_begin(app *a);   /* BEGIN IMMEDIATE (caller holds mu)                                 */
int dv_db_commit(app *a);  /* COMMIT, ROLLBACK on failure                                       */
void dv_db_rollback(app *a);
/* 0 found, 1 not found, -1 database error. */
int dv_db_asset_locked(app *a, long long id, dv_asset *out);
int dv_db_asset(app *a, long long id, dv_asset *out);

typedef struct dv_edit {
    long long id, edit_rev, meta_rev;
    char     *params;     /* NULL: none                                                        */
    char     *updated_at; /* NULL when params is NULL                                          */
} dv_edit;
void dv_edit_free(dv_edit *e);
int  dv_db_get_edit_locked(app *a, long long id, dv_edit *out); /* 0, 1 not found, -1        */

enum { DV_PUT_OK = 0, DV_PUT_NOT_FOUND = 1, DV_PUT_CONFLICT = 2, DV_PUT_LABEL = 3, DV_PUT_ERR = -1 };
/* catalog.Tx.PutEdit inside an open transaction: params NULL resets. *changed is 0 when the
 * params equal the stored ones. On DV_PUT_CONFLICT *out is the stored edit. */
int dv_db_put_edit_locked(app *a, long long id, const char *params, const long long *base_rev,
                          const char *label, dv_edit *out, int *changed);

/* ---- sessions and the core (dev_session.c) ------------------------------------------- */

typedef struct dv_src  dv_src;
typedef struct dv_base dv_base;
typedef struct dv_sess dv_sess;

typedef struct dv_fail {    /* a failure to report as an API error                           */
    int  status;            /* 0 = none                                                        */
    char code[32];
    char msg[256];
    char root[16];          /* root_offline: the root's role                                   */
} dv_fail;

int  dv_core_init(app *a);  /* once; 0 or -1                                                   */
okp_ctx *dv_core(void);
void dv_sweep(void);        /* idle sessions (10 min) and idle bases (2 min)                    */

/* The source of an asset's original (see dev_session.c "Originals"). */
dv_src *dv_src_get(app *a, const dv_asset *x); /* referenced; opens it on this thread if new   */
int     dv_src_wait(dv_src *s, dv_fail *f);    /* 0 open, -1 failed (f filled)                 */
void    dv_src_release(dv_src *s);
okp_image *dv_src_img(dv_src *s);
const okp_image_info *dv_src_info(dv_src *s);
const char *dv_src_defaults(dv_src *s);
/* Full image defaults of an asset (okp_params_default): the open source's, the original's
 * when it is on disk in the root, else the generic defaults. malloc'd. */
char *dv_image_defaults(app *a, const dv_asset *x);

/* Worker slots: every build, render, histogram, pick and export runs in one. cancelled is
 * polled while waiting (may be NULL). 0 or -1 (cancelled). */
int  dv_slot_acquire(int (*cancelled)(void *), void *arg);
void dv_slot_release(void);

/* Handlers of develop.c that need the session tables. */
int dv_open(app *a, const ok_request *req, ok_response *res, const dv_asset *x, const dv_edit *e);
int dv_close(const char *sid);
int dv_prefetch(app *a, const long long *ids, size_t n);

typedef struct dv_view {
    double   x, y, w, h;
    uint32_t out_w, out_h;
    int      no_crop;
} dv_view;

/* Render, histogram, pick: params_json NULL means the stored edit or the image defaults. */
int dv_render(app *a, const ok_request *req, ok_response *res, const char *sid, long long seq,
              const char *params_json, size_t params_len, const dv_view *v, int jpeg, int quality);
int dv_histogram(app *a, const ok_request *req, ok_response *res, const char *sid, long long seq,
                 const char *params_json, size_t params_len);
int dv_wbpick(app *a, const ok_request *req, ok_response *res, const char *sid,
              const char *params_json, size_t params_len, double x, double y, int no_crop);

/* Developed size (imaging.DevelopedSize). */
void dv_developed_size(uint32_t w, uint32_t h, uint32_t orientation, const okp_params *p,
                       int no_crop, uint32_t *dw, uint32_t *dh);

/* ---- export (dev_export.c) ----------------------------------------------------------- */

int dv_export_start(app *a, const ok_request *req, ok_response *res, const dj *body);
int dv_export_presets_list(app *a, const ok_request *req, ok_response *res);
int dv_export_presets_save(app *a, const ok_request *req, ok_response *res, const dj *body);
int dv_export_presets_delete(app *a, const ok_request *req, ok_response *res, long long id);

/* Field readers for request objects (develop.c). Each returns 1 present, 0 absent or null,
 * -1 after answering 400 (wrong type) for the dotted name prefix+name. */
int dv_f_int(ok_response *res, const dj *obj, const char *prefix, const char *name, long long *v);
int dv_f_num(ok_response *res, const dj *obj, const char *prefix, const char *name, double *v);
int dv_f_bool(ok_response *res, const dj *obj, const char *prefix, const char *name, int *v);
int dv_f_str(ok_response *res, const dj *obj, const char *prefix, const char *name, const dj **v);
int dv_f_arr(ok_response *res, const dj *obj, const char *prefix, const char *name, const dj **v);
int dv_f_obj(ok_response *res, const dj *obj, const char *prefix, const char *name, const dj **v);
/* Unknown members of obj (allowed is NULL-terminated): 400 naming the first. 0 or -1. */
int dv_f_known(ok_response *res, const dj *obj, const char *prefix, const char *const *allowed);

#endif
