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
 * The native daemon swaps it live too, with the same journal and the same file states. Its
 * restore job (backup.c) stages the checked snapshot at the same path and writes the same
 * journal, plus one member okphotosd ignores ("native": the staged copy's SHA-256 and size);
 * then, inside a live maintenance (app.h: no writer, no job, no reader, the catalog closed), it
 * runs backup_go_install_live, which is the start-up recovery below on the same journal. So a
 * crash at any point leaves exactly a state the next start - of this daemon or of okphotosd -
 * already resolves. A snapshot of an older catalog schema is migrated on its staged copy before
 * the journal is written (backup.c bk_stage_schema: go_catalog_upgrade_staged, after the copy's
 * hash, integrity and library were checked), so what the journal names is always a catalog of
 * exactly the shipped schema. At a start, with STATE/lock held and before the catalog is opened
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

/* What became of the journal. */
enum {
    BKG_NOTHING = 0,   /* there was none */
    BKG_INSTALLED = 1, /* the restored catalog is in place and completed */
    BKG_REJECTED = 2,  /* the staged copy failed its checks: the previous catalog stays */
    BKG_UNDONE = 3,    /* the swap was undone: the previous catalog is back (none on a new install) */
};

/* The same install while the daemon runs: the restore job calls it right after it wrote the
 * journal, inside a live maintenance with the catalog closed (app.h; a->db NULL, a->tier_mu and
 * a->mu held), so every check, every file step and every crash point is the start's. live: the
 * daemon's own store (config.json changes there and in memory together). A new install (no
 * catalog, "replaced": "") is installed here and only here. Returns 0 when the file at
 * STATE/catalog/okphotos.db is certain: *outcome BKG_REJECTED or BKG_UNDONE (why: the reason; the
 * previous catalog is in place and the journal is gone - also after an install that could not be
 * completed and was rolled back, as okphotosd's Restore does: config.json is then again what it
 * was before, in the file and in the running daemon), or BKG_INSTALLED (why: where the previous
 * catalog is kept): the restored catalog is in place and completed, config.json holds what the
 * restore gives it, and THE JOURNAL IS STILL THERE - the caller opens the catalog and then calls
 * backup_go_install_commit, or backup_go_install_revert when it does not open. -1 (err): not
 * certain and not undone; the journal stays for the next start and nothing may be served. */
struct go_store;
int backup_go_install_live(const go_layout *L, struct go_store *live, int *outcome, char *why, size_t whycap, char *err,
                           size_t errcap);
/* After BKG_INSTALLED, the restored catalog open in the daemon: the journal and the staging go.
 * 0, or -1 (the journal could not be removed: the next start would complete the restore again
 * over whatever was written since - serve nothing). */
int backup_go_install_commit(const go_layout *L, char *err, size_t errcap);
/* After BKG_INSTALLED, the restored catalog closed (it does not open, or must not be served):
 * config.json and the daemon's copy are put back as they were before the install, the journal
 * goes, and the previous catalog takes the catalog's name again in one rename (a new install has
 * none: the installed file is removed and there is no library again). 0, or -1 (err): nothing
 * certain, serve nothing. */
int backup_go_install_revert(const go_layout *L, struct go_store *live, char *err, size_t errcap);

/* The shipped schema as one text, "1:<sha256>,2:<sha256>,..." (what a catalog's schema_migrations
 * must read, in order; known after backup_go_recover ran at start). malloc'd, or NULL. */
char *bkg_shipped_migrations(void);

/* backup.c: GET /api/backup last_restore (what the start did with a staged restore). */
void backup_note_restore(const char *state, const char *snapshot, const char *msg);

/* Weak in main.c: the start hook runs only when this file is built. */
extern const int backup_go_restore;

#endif
