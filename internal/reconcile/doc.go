// Package reconcile verifies the library against the tier roots (quick, and deep as a
// resumable, throttled job), adds files in place, stores and applies the repair plans of a
// verify, reconciles a catalog restored from backup, and rebuilds the catalog from the roots and
// sidecars. Contract: docs/STORAGE.md sections 9 and 11 (and 8 for the repair state machines);
// docs/API.md 7 (POST /api/import/in-place), 8.2 to 8.6 (repair plans, verify), 2.3 (jobs) and
// 11 (error codes). Owned by WP-B7.
//
// Nothing here writes to a root. Every file access goes through internal/fsx (Walk, Fetch,
// Stat, Online); every repair that changes a root is an operation of the storage engine
// (internal/storage: restore, adopt, forget, remove_part, release_duplicate), so the replay
// rule, the blocked state of an offline root, the retries, the batch and the crash matrix
// cover them. Reconcile never deletes or overwrites an original.
//
// # API for WP-C4 (HTTP)
//
//	r, _ := reconcile.New(reconcile.Config{Catalog, Cache, Engine, Working, Picked, StateDir,
//		Describe, Jobs, Events, Settings, DeepRate, Busy})      // installs the engine's adopter
//	// or, with one engine per library session: s := reconcile.NewSessions(base); r, _ := s.For(cfg)
//
//	POST /api/storage/verify          r.VerifyJob(ctx, VerifyRequest{Depth, Roles}) → {job_id};
//	                                  or as the body of the caller's own storage_verify job:
//	                                  r.Verify(ctx, req, task) → *VerifyResult (the job result,
//	                                  partial with complete=false on cancel or error)
//	POST /api/import/in-place         r.AddInPlaceJob(ctx, InPlaceRequest{Folder, Tier}) → {job_id};
//	                                  or r.AddInPlace(ctx, req, task) → *InPlaceResult
//	GET  /api/storage/plan?plan_id=r_ r.RepairPlan(ctx, planID) → *RepairPlan
//	GET  /api/storage/plan/items      r.RepairPlanItems(ctx, planID, kind, after, limit) (items, next)
//	POST /api/storage/apply (r_…)     r.ApplyRepair(ctx, planID, kinds) → storage.ApplyResult
//	                                  (route by IsRepairPlanID: r_ is a repair plan, p_ the sync plan)
//	after a restore, and at start     r.AfterRestore(ctx) → verify job id, or "" (no reconcile
//	                                  needed, or a tier root is offline: the flag stays)
//	nightly deep verify slices        r.Start() / r.Close() (settings deep_verify)
//	POST /api/storage/rebuild[/install], okphotosd rebuild-catalog (cmd/okphotosd)
//	                                  reconcile.Rebuild(ctx, RebuildConfig, task) → *RebuildReport;
//	                                  then reconcile.InstallCandidate(catalogPath, candidate, now)
//	                                  with the catalog closed
//
// Errors map to docs/API.md 11 with ErrorCode(err) → (status, code, extra): *BadRequestError
// (400 bad_request, param), *RootOfflineError (503 root_offline, root), *jobs.RunningError
// (409 job_running), *storage.StaleError (409 plan_stale; current_plan_id is null for a repair
// plan), storage.ErrPlanEmpty (409 plan_empty), *storage.KindsError (400, param kinds). Job
// errors carry their code through an ErrorCode method: root_offline, io_error, read_error,
// bad_request.
//
// # Wiring notes for WP-C4
//
//   - Describe is internal/ingest's first decode (this package does not import ingest, so that
//     its tests and worker processes do not link the C core):
//     Describe: func(ctx context.Context, p, name string, sha [32]byte, size int64) (catalog.NewAsset, error) {
//     d, err := in.Describe(ctx, p, name, sha, size, nil); return d.Asset, err }
//   - Create the Reconciler when the library session opens (Sessions.For), not on the first
//     request: an adopt repair that the engine's recovery resumes needs the adopter (it waits
//     with backoff until it is installed).
//   - The seam of storageapi (Verifier, InPlacer, RepairPlans with an Env per call) maps one to
//     one: Verify(ctx, env, req, t) → s.For(cfg from env).Verify(ctx, VerifyRequest{Depth,
//     Roles}, t); AddInPlace → AddInPlace(ctx, InPlaceRequest{Folder, Roles}, t); Plan, Items,
//     Apply → RepairPlan, RepairPlanItems, ApplyRepair. The verify after a restore needs no flag:
//     Verify reads backup.ReconcileNeeded itself and clears it when it completes over both roots.
//   - DeepRate defaults to 32 MiB/s; Busy defaults to "an apply, import, add in place or export
//     job runs, or the engine has an operation running".
//
// # Verify (quick)
//
// Lists both tier roots (fsx.Walk; .okphotos/ and the trash are not entered; names starting with
// '.' are ignored, temp files are not) and compares them with two catalog snapshots, one taken
// before and one after the walk: only an asset that is the same in both and has no live operation
// is judged, and every place the catalog or a live operation accounts for is known. Findings:
//
//	missing         no file at the recorded place                  → restore | forget (held)
//	size_mismatch   a file with another size there                 → restore | forget (held)
//	misplaced       the copy is missing, a file with its name and   → adopt (re-pointed once the
//	                size is elsewhere (another tier, another folder)  engine's check and the
//	                                                                   adopter's hash agree)
//	both_tiers      a copy in the other tier beside an intact one  → release_duplicate (or the
//	                                                                   planned promote/demote)
//	unknown         a file the catalog does not account for        → adopt (add in place)
//	leftover_part   a temp file no live operation owns             → remove_part
//	sidecar_stale   the sidecar beside an intact copy is missing,  → the normal plan's
//	                stale, unreadable or for other bytes             sidecar_put (verify records
//	                                                                   sidecar_rev_stored)
//	hash_mismatch   (deep only) the bytes are not the asset's      → restore | forget (held)
//
// restore is chosen when the SSD has a copy (the cache's original, or the inbox copy), forget
// otherwise. An offline root is refused before anything is read (503 root_offline); after the
// walk every walked root's marker is checked afresh (waiting out the cached check), so a root that
// went away during the walk ends the verify as root_offline with nothing recorded: nothing is
// ever reported missing for an unmounted root. The findings are the stored repair plan
// (verify_runs, verify_findings: migration 0003); its id is r_<stamp>_<run>; it is stale once a
// newer verify of the same roots finished or after 24 hours, and each group is applied once.
//
// # Verify (deep): resume and throttle
//
// The walk as above, then every original of the roots is read with fsx.Fetch and hashed, in
// asset id order. Each file's result (stored_verified_at, or NULL and a hash_mismatch finding)
// and the run's cursor are one catalog transaction: a cancel, a slice end, a root error or a
// SIGKILL leaves the run paused (or running, after a kill) at the last finished file, and the next
// deep verify of the same roots continues after it without reading a finished file again (it
// walks again: the roots may have changed). A byte-rate limit (Config.DeepRate) holds over the
// whole run; between files the run waits while foreground work runs (Config.Busy); a slice
// (VerifyRequest.Slice; the nightly scheduler uses deep_verify.slice_minutes) ends the job done
// with complete=false and the position saved. Read errors are retried three times; then the run
// pauses (io_error). An offline or stalled root pauses it (root_offline). A mismatch is never
// repaired by verify: the copy keeps its bytes until a restore moves it into the trash.
//
// # Add in place
//
// Walks the folder on the tier root(s); a file the catalog or a live operation already accounts
// for is known without being read. Every other file is read once into the cache (CACHE/tmp, then
// adopted into originals when the cap has room), checked against the library by hash (the same
// bytes: known, not catalogued twice), described by internal/ingest (metadata, renditions,
// truncation), and recorded where it is in one transaction: tier from the root, stored_path the
// file's path, verified now, marks/keywords/edit from its sidecar as stored (R5), and RAW+JPEG
// stacks as import makes them. A file in the picked root without a sidecar gets flag pick (R4:
// the tier follows the flag), so the plan writes its sidecar and plans no demotion. An empty file
// is reported damaged and not catalogued. Nothing is written to a root; the only later writes are
// the sidecars the plan calls for. A killed run simply runs again.
//
// # Catalog rebuild
//
// Rebuild reads every original under both tier roots once, groups copies by hash, keeps one
// asset per hash (the copy in the tier its sidecar's flag asks for), and writes a complete
// candidate catalog: folders, the marks as stored (a starred photo that was unpicked on purpose
// stays unpicked), keywords, the current edit as the one entry of its history, stacks. Its report
// lists what it could not use and NotRecovered says what a rebuild cannot bring back.
//
// # After a restore
//
// When backup.ReconcileNeeded is set, a complete verify of both tier roots also takes over the
// metadata of sidecars that are newer than the restored catalog (R5) and clears the flag. Its
// repair plan brings back what happened since the snapshot: photos imported since (adopt), photos
// moved between tiers since (misplaced: re-pointed, with their newer sidecar).
//
// # The gate
//
// TestGate* tests (make storage-gate): TestGateRepairCrashMatrix (SIGKILL before and after every
// executor step of every repair kind, and of the sync operations they lead to, then restart and
// convergence), TestGateRepairFaults (fsx.Faulty faults during the repairs), TestGateInPlaceKill
// and TestGateDeepVerifyKill (SIGKILL inside every read and after every recorded file). make test
// runs samples of each.
package reconcile
