// Package backup snapshots the catalog, writes it to the backup root, keeps the manifest and the
// retention rules, schedules backups, and restores. Contract: docs/STORAGE.md section 10,
// docs/API.md section 9 (and the `backup` event of section 2). Owned by WP-B6.
//
// # A backup (Service.Run)
//
//  1. Repair what an interrupted run left: staging files in STATE/snapshots, `local` rows in
//     the catalog's backups table, temp files in catalog/ on the root, and a latest.json that
//     does not parse or names a snapshot that is missing or has another size.
//  2. With the backup root offline (marker missing, foreign, stalled) stop here: root_offline,
//     nothing staged, nothing written.
//  3. Snapshot with the SQLite online backup API into STATE/snapshots (no downtime; one read
//     transaction pins one point in time), PRAGMA integrity_check on the copy, gzip and SHA-256
//     in one streaming pass. A `local` row records it.
//  4. Put catalog/okphotos-<stamp>.db.gz (fsx: temp name, fsync, rename without replacing),
//     then verify it by Fetch and hash. A mismatch removes the file. The row becomes `ok`.
//  5. The manifest, catalog/latest.json, as Remove + Put, read back and checked together with
//     its snapshot in one listing. The manifest is the commit (I6: it never names a missing or
//     partial snapshot); when a check fails it is removed.
//  6. Retention (Prune: 7 daily, 4 weekly, 12 monthly by UTC day, ISO week and month; never the
//     snapshot the manifest names nor the newest verified one). A kept file the catalog does
//     not record as verified is first read through gzip to the end; a damaged one is removed.
//     Rows follow the root (pruned rows deleted, vanished ones `missing`). A retention error is
//     reported in Result.RetentionError; the backup stays committed.
//  7. A last check (manifest read-back, then one listing of catalog/ with both sizes) catches a
//     write the mount lost after acknowledging it; the manifest is removed then.
//
// The staging file is removed on every path. Errors are *Error with the codes of API.md 11
// (root_offline, no_library, io_error, no_space, timeout, hash_mismatch, …); Retryable ones
// are retried by the scheduler with the fsx backoff (5 s doubling to 10 min).
//
// # Exported API (C4: HTTP, D5: UI, E1: storage gate)
//
//	svc, _ := backup.New(backup.Options{StateDir, Catalog: func() *catalog.Catalog, Root: func() fsx.Volume,
//	                                    Config: store, Jobs: jobManager, Events: hub})
//	svc.Start(); defer svc.Close()            // the scheduler: daily at `at` (local), interval, off
//	svc.Status(ctx)                            // GET /api/backup (catalog only, no root I/O)
//	svc.Snapshots(ctx)                         // the catalog's backups rows, newest first
//	svc.RunNow()                               // POST /api/backup/run: a `backup` job; result Result
//	svc.Run(ctx, task)                         // one backup, synchronously (the job body; E1)
//	svc.AfterApply()                           // hook for the end of an applied batch (B4 / C4)
//	svc.Schedule(); svc.SetSchedule(ctx, b)    // backup.* settings; SetSchedule persists via Config
//	svc.Reload()                               // after PUT /api/settings changed config.json
//	backup.OpenRoot(path, libraryID)           // a backup root by path (restore on a new install)
//	backup.ListRoot(ctx, vol, cat)             // GET /api/backup/snapshots
//	svc.Restore(ctx, req, handover, task)      // POST /api/backup/restore (run it as a `restore` job)
//	backup.Recover(stateDir, store, open)      // at daemon start, before opening the catalog
//	backup.ReconcileNeeded / ClearReconcileNeeded  // B7: a restore needs a reconcile
//	backup.Prune, SnapshotName, ParseSnapshotName, Manifest, CodeOf
//
// Events: the Service publishes `backup` (running, idle, failed; with last and next_at) on
// every change, and after a restore `assets` (reason restore, ids null), `folders` (restore)
// and `settings` (when config.json was written). `root` events and the quick verify after a
// restore are C4's.
//
// # Triggers
//
// Daily at `at` in Options.Location (a missed time is caught up at once), every
// interval_minutes, after each applied batch (AfterApply, when after_apply is on), and Back up
// now. One backup or restore runs at a time (a run lock; and the `backup` job kind is
// exclusive). A scheduled backup is skipped without a job when the backup root is offline (the
// status and the event say failed/root_offline; retried with backoff), and when the catalog's
// generation has not moved since the last successful backup of this process.
//
// # Restore and the hand-over
//
// Restore fetches the chosen snapshot into STATE/snapshots, checks its hash against the
// manifest (or the catalog's record) when one names it, gunzips it (CRC and length checked),
// runs PRAGMA integrity_check, checks the schema version (newer: snapshot_invalid wrapping
// ErrSchemaTooNew, and the daemon is never detached; older: migrated on the staged copy) and
// the library id against the root's marker. With Snapshot "" it takes the manifest's snapshot
// and falls back to the newest file that passes every check. Only then:
//
//  1. STATE/snapshots/restore.json (the journal) is written;
//  2. Handover.Detach: the daemon enters "restoring" (catalog endpoints 503, workers stopped)
//     and hands over its catalog, which Restore closes;
//  3. the previous catalog is renamed to okphotos.db.replaced-<stamp> (with any -wal/-shm);
//  4. the checked copy is renamed to STATE/catalog/okphotos.db and opened (OpenCatalog);
//     if it does not open, the previous catalog is put back, reopened and attached;
//  5. inside the new catalog: the snapshot's backups row (`ok`), no `local` rows, and the
//     reconcile flag (SettingReconcile; ReconcileNeeded);
//  6. the journal is removed; the root paths and settings recorded in the snapshot are written
//     to config.json (Options.Config; invalid parts are kept and reported in Warnings);
//  7. Handover.Attach(new catalog); the daemon leaves "restoring". C4 then sets the backup root
//     it restored from, reopens the roots and starts the quick verify (verify_job_id).
//
// A crash between 1 and 6 is resolved by Recover at the next start: before step 4 the previous
// catalog is put back (the restore did not happen), after it the restore is completed.
// Restore over an existing catalog needs RestoreRequest.Replace (else library_exists).
//
// # Not here
//
// No SQLite file is ever opened on the backup root, and every root access goes through fsx.
// Linux and macOS; only Linux is exercised by the tests.
package backup
