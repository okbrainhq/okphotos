// Package storage is the storage engine (PLAN.md 6, WP-B4): the planner (plan = diff of desired
// and actual state), the executor (every operation of PLAN 6.7 as a resumable state machine
// recorded in the catalog's ops table), the apply policies, and the startup recovery. Contract:
// docs/STORAGE.md (states, the diff of 7.3, the steps of section 8, the sidecar of section 9,
// the rule tables of section 12) and docs/API.md section 8 with the op, batch and plan events
// of section 2. This package produces what those endpoints and events carry; WP-C4 writes the
// handlers.
//
// All root I/O goes through internal/fsx; the engine never builds a root path. The catalog is
// the engine's only memory: nothing about an operation lives in the process alone, so a process
// killed at any step resumes from ops.step, and every step first checks whether its effect
// already exists.
//
// # API for WP-C4 (HTTP)
//
//	eng, _ := storage.New(storage.Config{Catalog, Cache, Working, Picked, StateDir, Events, Jobs,
//		Settings, AfterBatch})
//	eng.Start(ctx)                              recovery (Recover), then executor, policies, plan events
//	eng.Close()                                 stops between steps; nothing is lost, Start resumes
//
//	GET  /api/storage/plan                      p, _ := eng.Plan(ctx); p marshals to the body
//	GET  /api/storage/plan/items                eng.PlanItems(ctx, planID, kind, after, limit)
//	                                            (*StaleError → 409 plan_stale, *KindsError → 400)
//	POST /api/storage/apply                     eng.ApplyJob(ctx, planID, kinds) → {job_id, batch_id};
//	                                            ErrPlanStale, ErrPlanEmpty, ErrBadKinds,
//	                                            *jobs.RunningError → 409 job_running.
//	                                            Approving held demotions is kinds ["demote"]
//	                                            (ApproveDemotions). Job cancel cancels the batch
//	                                            cleanly (CancelBatch): between steps, and never
//	                                            past a commit point.
//	GET  /api/storage/ops                       eng.ListOps(ctx, OpFilter) + eng.OpCounts(ctx)
//	POST /api/storage/ops/retry                 eng.RetryOps(ctx, ids, allFailed)
//	POST /api/storage/trash/empty               eng.EmptyTrashJob(ctx, confirm) (ErrNotConfirmed → 400)
//	GET  /api/status                            eng.Status(ctx); eng.TrashCount(ctx)
//	batches                                     eng.Batch(ctx, id), eng.ListBatches(ctx, limit)
//	any API input                               eng.Touch() (the idle policy counts from it)
//
// Events (events.Publisher from Config.Events): `op` on every state change of an operation,
// `batch` while a batch runs and when it ends, `assets` with reason storage when an asset's
// place changed, and `plan` when the diff changed (at most one a second, and only when plan_id
// differs from the last one sent).
//
// # Wiring notes for WP-C4
//
//   - The plan event has two triggers. The engine sends it after its own work (operations
//     ending change the diff). Writes outside the engine (marks, moves, trash in WP-C2; edits in
//     WP-C3) reach it in either of two ways, and one is enough: (a) keep C2's debounced
//     publisher and give it the real planner,
//     library.SetPlanSource(func(ctx, _) { p, err := eng.Plan(ctx); return storage.PlanEvent(p), err }),
//     so that libraryapi.API.PlanChanged (which C3's develop.Options.EditsChanged is already
//     wired to) publishes the engine's plan; or (b) call eng.NotifyChanged() from those hooks and
//     let the engine publish. With (a) the two publishers may now and then send the same plan
//     twice; the payload is identical, so that is harmless.
//   - Edits need nothing else: catalog.PutEdit bumps meta_rev, which is all the planner looks
//     at, so an edit shows as one sidecar_put however many edits preceded the apply.
//   - Config.AfterBatch is the after-batch hook: wire backup's Service.AfterApply there
//     (func(int64, storage.BatchSummary) { svc.AfterApply() }). It also fires for batches
//     started by the scheduled and idle policies, which no handler sees.
//   - Config.Settings is read on every use; return the current config.json values.
//   - Import: ingest.Config.Storer = eng.Storer().
//
// # The hand-off of import (WP-B5)
//
// Storer (eng.Storer()) has the method set of ingest.Storer,
// Store(ctx, assetID, inboxPath) error, matched structurally: neither package imports the
// other. It is Engine.StoreInbox without the operation record: it queues the store operation
// of the asset whose verified copy is STATE/inbox/<import_id>/<sha>.<ext> and returns when the
// ops row is durable, without waiting for the copy. It is idempotent per asset for the whole
// life of the operation (live, done, pruned), so a resumed import may call it again at any
// time. From the hand-off on, the inbox file belongs to the engine; the operation's last step
// adopts it into the cache (cache.Adopt) or removes it when the cache has no room, and that
// drains the inbox. Store and StoreTx are the same entry point for callers that have no path
// (they find the file from the asset row; StoreTx runs inside the caller's transaction and
// needs Kick after the commit). An asset in the inbox that has no store operation at startup
// (the import died before the hand-off) gets one from the recovery.
//
// The inbox layout is STORAGE.md 4: InboxDir, InboxRel, InboxFile and OriginalExt name it.
//
// # Operations and their commit points
//
// ops.step holds the next step; the commit point is the catalog transaction after which the
// asset is where the operation wanted it.
//
//	store         mkdir → put → verify → COMMIT → unpin
//	              not batched, starts at once. Commit: tier '' → working. Only after it is the
//	              inbox copy adopted into the cache, and only after the stored copy was looked
//	              at once more.
//	promote,      local → mkdir → put → verify → COMMIT → sidecar │ recheck → release → done
//	demote        the two-phase batch. Phase 1 (to the bar) per operation: copy, verify by
//	              reading the file back (size and SHA-256, STORAGE.md 8), then commit: the
//	              catalog switches the asset to the destination, then its sidecar is written
//	              there. Phase 2 opens when every copy of the batch has ended: the destination
//	              is checked again, and only then is the source removed. A destination that
//	              went missing takes the commit back; the source is still there.
//	move          mkdir → rename → rename_sidecar → COMMIT (stored_path follows the rename)
//	sidecar_put   build → remove → put → COMMIT (sidecar_rev_stored)
//	trash         mkdir → rename → rename_sidecar → COMMIT (into the root's trash directory)
//	empty trash   a separate, confirmed job: catalog rows first, then the files
//
//	restore       local → check → put → verify → COMMIT          the repair kinds of a verify
//	adopt         check → adopt (the Adopter's transaction)        plan (STORAGE.md 8.7; WP-B7,
//	forget        check → COMMIT (the asset row goes)              internal/reconcile, stores the
//	remove_part   remove                                           plan and calls ApplyRepair /
//	release_dup.  verify → check → release                         ApplyRepairJob; SetAdopter)
//
// Failures are classified by fsx (Classify): retryable ones back off (fsx.Jitter) and try the
// same step again, permanent ones end the operation as failed with the code of STORAGE.md 12,
// and a root that is offline, stalled or foreign parks its operations as blocked with nothing
// written (I8); they resume by themselves when the root is back. A copy that fails
// verification is never deleted: it is moved to the root's trash directory.
//
// # Plan and policies
//
// Plan groups the per-asset diff (catalog.Asset.PlanKind) into promote, demote, move,
// sidecar_put and trash with counts and bytes; assets with a live operation are in in_flight
// instead; damaged files are never promoted; an operation whose root is not online is listed
// as blocked (root_offline), and an apply records it in that state: it writes nothing until
// the root is back online (offline, stalled and foreign roots alike, I8). Demotions are held under the scheduled and idle policies unless
// auto_demote is set; they wait for an explicit apply of the demote kind. The policies run on
// Config.Clock (PolicyTick evaluates once; tests drive it by hand).
//
// # The gate
//
// `make storage-gate` runs the TestGate* tests with OKPHOTOS_GATE=1: the crash matrix (a worker
// process SIGKILLed at every executor step and every root step of every operation kind,
// restarted, invariants I1-I4 and I8 checked, convergence to the planned state) and the fault
// matrix through fsx.Faulty. The harness is the package storagetest; WP-E1 adds its own
// TestGate* tests with it.
package storage
