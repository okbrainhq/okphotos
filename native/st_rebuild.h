/* st_rebuild.h - the catalog rebuild of docs/API.md 8.8 and STORAGE.md 11 for the native daemon
 * (st_rebuild.c: the endpoints and the job; st_rebuild_install.c: the staged install).
 *
 *   POST /api/storage/rebuild          {working?, picked?} -> 202 {job_id} (catalog_rebuild)
 *   POST /api/storage/rebuild/install  {rebuild_id, replace} -> 202 {job_id} (catalog_rebuild)
 *
 * The candidate is built in ROOT/state/catalog/rebuild/ (candidate.db; rebuild.json once it is
 * complete, report.json with the whole report). Nothing on a root is written. A native root's
 * install does not swap the catalog of a running daemon: the job closes the writer gate and
 * stages the candidate (install.json, phase "staged"); the next start installs it with
 * storage_rebuild_recover before the catalog is opened, keeping the previous catalog as
 * okphotos.db.replaced-<stamp>. A Go library's install (--state, st_rebuild_go.c) is live: the
 * job itself replaces the open catalog through app.h's live catalog maintenance. */
#ifndef ST_REBUILD_H
#define ST_REBUILD_H

#include "app.h"

#include <stdint.h>

/* Start-up hook (main.c, right after backup_recover, a->db == NULL): installs a staged rebuilt
 * catalog after checking it again (size, SHA-256, SQLite integrity, the marker's library_id), or
 * completes an install a crash interrupted. A candidate that fails its checks is not installed
 * (its journal is renamed install.rejected-<stamp>.json; the current catalog stays). Returns 0,
 * or -1 when the catalog's state is not certain (the daemon must not start). Until main.c calls
 * it, POST /api/storage/rebuild/install answers 501 and stages nothing. */
int storage_rebuild_recover(app *a);

/* A Go library (--state; st_rebuild_go.c, native/RECONCILE.md "Go library"). Start-up hook of
 * main.c's go_prepare: under STATE/lock, after any restore journal was dealt with and before the
 * catalog is opened. The install journal a kill left (STATE/catalog/rebuild/install.json; the
 * install itself is done live by its job, which runs this same code with the catalog closed) is
 * checked again (the file's size and SHA-256, SQLite integrity, the shipped schema, the
 * library, and that the catalog it replaces recorded no change since it was staged) and then
 * installed: the previous catalog kept as okphotos.db.replaced-<stamp> (a hard link, so there is a
 * catalog at every instant), the candidate renamed over it; an interrupted install is completed.
 * A candidate that fails a check is not installed (journal renamed install.rejected-<stamp>.json,
 * the catalog untouched). Returns 0 (nothing to do, or rejected), 1 (installed: read the layout
 * again), -1 with err when the state is not certain (do not start; nothing was changed). */
struct go_layout;
int storage_rebuild_go_recover(const struct go_layout *L, int count, const char *(*sha_of)(int version), char *err,
                               size_t errcap);

/* ---- internals shared by st_rebuild.c and st_rebuild_install.c ---- */

/* 1 once storage_rebuild_recover ran in this process. */
int st_rebuild_hook_ran(void);

/* Checks the candidate file in the rebuild directory rbfd: a private regular file of the owner
 * (no symbolic link, no -wal/-journal beside it), size and SHA-256 equal to the expected ones
 * when given (NULL / -1: they are computed into sha_out / size_out), PRAGMA integrity_check ok
 * and settings.library_id equal to library_id. path is its absolute path (for SQLite, opened
 * read-only and never followed through a symlink). 0 ok, else -1 with why. */
int st_rebuild_check_candidate(int rbfd, const char *path, const char *library_id, const char *want_sha, long long want_size,
                               char sha_out[65], long long *size_out, long long *assets, char *why, size_t cap);

/* file:<path>?immutable=1 for sqlite3_open_v2 with SQLITE_OPEN_URI (malloc'd or NULL). */
char *st_rebuild_immutable_uri(const char *path);

/* Writes name in dirfd atomically (tmp file, fsync, rename, fsync of the directory). 0 or -errno. */
int st_rebuild_write_file(int dirfd, const char *name, const char *text);

#endif
