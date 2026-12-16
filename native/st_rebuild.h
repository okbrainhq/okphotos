/* st_rebuild.h - the catalog rebuild of docs/API.md 8.8 and STORAGE.md 11 for the native daemon
 * (st_rebuild.c: the endpoints and the job; st_rebuild_install.c: the staged install).
 *
 *   POST /api/storage/rebuild          {working?, picked?} -> 202 {job_id} (catalog_rebuild)
 *   POST /api/storage/rebuild/install  {rebuild_id, replace} -> 202 {job_id} (catalog_rebuild)
 *
 * The candidate is built in ROOT/state/catalog/rebuild/ (candidate.db; rebuild.json once it is
 * complete, report.json with the whole report). Nothing on a root is written. As a restore, the
 * install never swaps the catalog of a running daemon: the job closes the writer gate and stages
 * the candidate (install.json, phase "staged"); the next start installs it with
 * storage_rebuild_recover before the catalog is opened, keeping the previous catalog as
 * okphotos.db.replaced-<stamp>. */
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

/* Writes name in dirfd atomically (tmp file, fsync, rename, fsync of the directory). 0 or -errno. */
int st_rebuild_write_file(int dirfd, const char *name, const char *text);

#endif
