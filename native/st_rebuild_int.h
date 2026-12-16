/* st_rebuild_int.h - what st_rebuild.c (the endpoints and the job of either layout),
 * st_rebuild_install.c (a native root's staged install) and st_rebuild_go.c (a Go library:
 * roots, candidate, install) share. Not for other modules: see st_rebuild.h. */
#ifndef ST_REBUILD_INT_H
#define ST_REBUILD_INT_H

#include "st_rebuild.h"
#include "st_adopt.h"

/* rebuild.json: the complete candidate (st_rb_meta_read: 0 with the fields, 1 none, -1 not
 * readable or not one this daemon built). unread: files of the roots the candidate does not
 * hold because they could not be read or catalogued (0: the scan was complete; -1: the candidate
 * records no count, which is never taken for a complete scan). */
typedef struct st_rb_meta {
    char rebuild_id[64], library_id[40], working[PATH_MAX], picked[PATH_MAX], sha[72];
    long long size, assets, unread;
} st_rb_meta;
int st_rb_meta_read(int rbfd, st_rb_meta *m);

/* The argument of a rebuild or install job (st_rb_arg_destroy releases storage's slot 0). */
typedef struct st_rb_arg {
    st_state *st;
    unsigned token;
    char working[PATH_MAX], picked[PATH_MAX];
    char rebuild_id[64];
    char library_id[33]; /* rebuild: the library of the roots' markers */
} st_rb_arg;
void st_rb_arg_destroy(void *p);

/* st_rebuild.c */
int st_rb_open_dir(st_state *st, int create);               /* the rebuild directory: fd or -errno */
void st_rb_cand_path(st_state *st, char *out, size_t cap);  /* candidate.db, absolute */
int st_rb_staged(int rbfd);                                 /* install.json is there */
int st_rb_other_job_running(st_state *st, ok_response *res, const char *what); /* 1: answered 409 */
int st_rb_busy_slot(st_state *st, ok_response *res, long long busy, const char *what);

/* ---- st_rebuild_go.c: a Go library (--state) ------------------------------------------------ */

/* STATE/catalog/rebuild (storageapi RebuildDir), created 0700 when create; a directory of this
 * user that nobody else can write, never a symbolic link. fd or -errno. */
int st_rbgo_open_dir(st_state *st, int create);
/* The working (0) or picked (1) root of config.json ("" when unset), malloc'd. */
char *st_rbgo_config_root(st_state *st, int tier);
/* fsx.ValidRootLocation and CheckRoots for a rebuild's path: a clean absolute path outside STATE
 * and CACHE, or an okdisk://host/Share URI. 1 ok, else 0 with the API's reason and message. */
int st_rbgo_path_ok(st_state *st, const char *role, const char *path, char *reason, size_t rcap, char *msg, size_t mcap);
/* Opens path as the root of role: a local directory by its marker, an okdisk:// root only when
 * the operator authorized its endpoint (never contacted otherwise) and then with the marker's
 * identity, so the server guards every call. library_id "" accepts any library (the marker
 * read is in r->marker). Nothing is written. */
void st_rbgo_open_root(st_state *st, const char *role, const char *path, const char *library_id, st_root *r);
/* An okdisk root no longer answers as this library's root of its role: nonzero. */
int st_rbgo_root_lost(const st_root *r);
/* A new catalog at path as okphotosd creates one (every shipped migration, WAL) with
 * settings.library_id and the copies of config.json (root paths: the ones given), opened for the
 * rebuild. NULL with why. */
sqlite3 *st_rbgo_make_candidate(st_state *st, int rbfd, const char *path, const char *library_id, const char *working,
                                const char *picked, char *why, size_t cap);
/* One original read once: hashed (an okdisk download is checked against the server's hash),
 * described by the import's first decode, its renditions written to CACHE. 0 or an st_fs error. */
int st_rbgo_fetch(st_state *st, ok_job *job, const st_root *r, const char *rel, st_found *f);
/* insertDescribed into the candidate db, row for row as okphotosd's Tx.InsertAsset. */
int st_rbgo_insert(sqlite3 *db, const st_found *f, const char *name, const st_scread *sr, st_cat_out *out);
/* The closed candidate made private and synced with its directory. 0 or -errno. */
int st_rbgo_sync_candidate(int rbfd);
/* POST /api/storage/rebuild/install and GET /api/storage/rebuild of a Go library. */
int st_rbgo_h_install(st_state *st, const ok_request *req, ok_response *res);
int st_rbgo_h_status(st_state *st, const ok_request *req, ok_response *res);

#endif
