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
 * POST /api/backup/restore, GET and PUT /api/settings.
 * Returns 1 when the path is not one of these, 0 when a response was set, -1 on an internal
 * failure (no response set). Takes a->mu itself; call it without holding a->mu. */
int backup_handle(app *a, const ok_request *req, ok_response *res);

/* At daemon start: completes or undoes a restore that a crash interrupted (the journal
 * state/snapshots/restore.json) and clears staging leftovers. Call before serving; a->db may
 * be NULL (left NULL) or open (closed and reopened when a journal is found). Returns 0, or -1
 * when the catalog could not be put in a consistent state (the daemon should not start). */
int backup_recover(app *a);

#endif
