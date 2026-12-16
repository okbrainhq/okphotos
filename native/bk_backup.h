/* bk_backup.h - catalog backup, restore and settings for the native daemon (native/backup.c).
 * Contracts: docs/API.md sections 9 (Backup) and 10 (Settings), docs/STORAGE.md section 10.
 *
 * Native layout (inside the one marked root, a->root):
 *   state/catalog/okphotos.db         the catalog (a->db), guarded by a->mu
 *   state/snapshots/                  staging for backups and restores; restore.json is the journal
 *   backup/catalog/okphotos-<stamp>.db.gz, backup/catalog/latest.json   the backup root
 *   temp/                             scratch for GET /api/backup/snapshots?validate=1
 * Settings live in the catalog's settings table (key "config"), so snapshots carry them.
 * Nothing outside a->root is read or written; HTTP clients cannot name other paths. */
#ifndef OKPHOTOS_BK_BACKUP_H
#define OKPHOTOS_BK_BACKUP_H

#include "app.h"

/* Routes GET /api/backup, POST /api/backup/run, GET /api/backup/snapshots,
 * POST /api/backup/restore (installed live, by this process), GET and PUT /api/settings; for a
 * served Go library also POST /api/storage/previews/build and /warm (pv.h, native/pv_publish.c),
 * backups to and restores from an authorized okdisk:// backup root, and the restore of a new
 * install from a marked backup root (native/EXISTING.md "Backup", "Restore").
 * Returns 1 when the path is not one of these, 0 when a response was set, -1 on an internal
 * failure (no response set). Takes a->mu itself; call it without holding a->mu. */
int backup_handle(app *a, const ok_request *req, ok_response *res);

/* At daemon start, with the root locked and BEFORE the catalog is opened (a->db must be NULL;
 * it stays NULL; the catalog file may be missing after a crash mid-install): a restore whose job
 * a crash interrupted - the job itself installs it live otherwise (app.h "Live catalog
 * maintenance") - is installed (journal state/snapshots/restore.json, phase "staged"), after
 * checking the staged copy again, or completed ("installing"), and staging leftovers are
 * cleared. A staged copy that fails its checks is not installed: the current catalog stays and
 * GET /api/backup reports it (last_restore). Returns 0, or -1 when the catalog's state is not
 * certain (the daemon must not start). */
int backup_recover(app *a);

/* 1 while a restore journal waits for the next start (app.h): only after a live install that
 * ended with no catalog open. */
int backup_restore_pending(app *a);

#endif
