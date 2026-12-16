/* bk_restore_go.h - a catalog restore of a served Go library (okphotos-native --state) with
 * okphotosd's own journal, staging, lock and catalog identity (internal/backup/restore.go;
 * native/EXISTING.md "Restore"). native/bk_restore_go.c.
 *
 * okphotosd swaps the catalog live under the journal STATE/snapshots/restore.json
 * ({staged, catalog, replaced, snapshot, library_id, keep_settings}): the checked snapshot is
 * staged as STATE/snapshots/restore-okphotos-<stamp>.db, the previous catalog moves aside to
 * STATE/catalog/okphotos.db.replaced-<stamp>, the staged copy is renamed into place, and
 * backup.Recover (at start, before the catalog opens) completes a swap that got that far or
 * undoes one that did not.
 *
 * The native daemon never swaps the catalog it serves. Its restore job (backup.c) stages the
 * checked snapshot at the same path and writes the same journal, plus one member okphotosd
 * ignores ("native": the staged copy's SHA-256 and size), then keeps every write refused until
 * the restart. At the next start, with STATE/lock held and before the catalog is opened
 * (main.c go_prepare), backup_go_recover:
 *   - a journal staged by this daemon: re-checks the staged copy (private regular file, SHA-256,
 *     WAL, quick_check, exactly the shipped migrations, the journal's library_id = the current
 *     catalog's, no work in progress), keeps the previous catalog by a hard link
 *     (okphotos.db.replaced-<stamp>) and renames the staged copy over the catalog (the catalog
 *     file exists at every instant), then completes it as Recover does; a copy that fails is
 *     never installed (undone, reported by GET /api/backup last_restore);
 *   - any journal (also okphotosd's own): Recover's rules - staged copy present or catalog gone:
 *     undo (the previous catalog back); otherwise complete (backups row, no local rows, the
 *     reconcile flag, the snapshot's root paths and settings into config.json as applyConfig,
 *     then the catalog copies of config.json);
 *   - no journal: restore-* staging leftovers removed (cleanRestoreStaging), and a replaced-*
 *     name that is a second link of the catalog itself removed.
 * A journal that is not exactly this shape, paths outside STATE/snapshots and STATE/catalog, a
 * completed catalog that is not exactly the shipped schema or not the journal's library: the
 * daemon does not start (okphotosd decides; nothing is touched).
 * If okphotosd starts instead, its own Recover undoes a staged (not yet swapped) restore: the
 * staged copy is removed and the current catalog stays. */
#ifndef OKPHOTOS_BK_RESTORE_GO_H
#define OKPHOTOS_BK_RESTORE_GO_H

#include <limits.h>
#include <stddef.h>

#include "go_layout.h"

#define BKG_NAME_MAX 64

typedef struct bkg_journal {
    char staged[PATH_MAX], catalog[PATH_MAX], replaced[PATH_MAX];
    /* backupRow (no JSON tags in Go: Name, At, Path, SHA256, Size, Schema, Assets, State) */
    char name[BKG_NAME_MAX], at[32], path[PATH_MAX], sha256[65], state[16];
    long long size, schema, assets;
    char library_id[33];
    int keep_settings;
    /* "native": staged by okphotos-native, installed at its next start */
    int native;
    char staged_sha256[65];
    long long staged_size;
    char staged_at[32];
} bkg_journal;

/* Writes STATE/snapshots/restore.json as config.AtomicWrite would (json.MarshalIndent "  ",
 * newline, 0600, fsync, rename, fsync of the directory). Paths must be valid UTF-8 without
 * control characters. 0, or -1 with err. */
int bkg_journal_write(const char *snapshots_dir, const bkg_journal *j, char *err, size_t errcap);

/* 1 when the journal exists (the paths of j are those of L), 0 when it does not, -1 when it
 * cannot be read or is not exactly the expected shape (err says why). */
int bkg_journal_read(const go_layout *L, bkg_journal *j, char *err, size_t errcap);

/* The "restore-" staging files of STATE/snapshots (cleanRestoreStaging): regular files only. */
void bkg_clean_staging(const char *snapshots_dir);

/* The Go stamp of t (backup.StampLayout, UTC): 20261216T101500Z. */
void bkg_stamp(long long t, char out[24]);

/* At start (main.c go_prepare), STATE/lock held, config.json read, before the catalog is
 * opened: the journal handled as above. count and sha_of(v): the shipped migrations.
 * Returns 0 (nothing to do, or done without touching config.json), 1 (done; config.json was
 * rewritten: read it again), -1 (do not start; err says why). */
int backup_go_recover(const go_layout *L, int count, const char *(*sha_of)(int version), char *err, size_t errcap);

/* backup.c: GET /api/backup last_restore (what the start did with a staged restore). */
void backup_note_restore(const char *state, const char *snapshot, const char *msg);

/* Weak in main.c: the start hook runs only when this file is built. */
extern const int backup_go_restore;

#endif
