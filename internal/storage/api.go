package storage

import (
	"context"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path"
	"path/filepath"
	"strings"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// ---- store: the entry point of import (WP-B5) -----------------------------------------------

// Store creates the store operation of an asset that sits hashed in the inbox and starts it at
// once (STORAGE.md 8.1; store operations are never batched). The operation row is durable when
// Store returns. It is idempotent: an asset that already has a live store operation gets that
// one back.
//
// What WP-B5 must have done first, in this order (STORAGE.md 13 step 4): the file is at
// InboxFile(STATE, import_id, sha, name), fsynced; the asset row exists with tier ” and the
// same import_id. Errors: *NotFoundError (asset), ErrConflict (already stored, or no
// import_id).
func (e *Engine) Store(ctx context.Context, assetID int64) (Op, error) {
	var op Op
	err := e.cat.Update(ctx, func(tx *catalog.Tx) error {
		var err error
		op, err = e.StoreTx(tx, assetID)
		return err
	})
	if err != nil {
		return Op{}, err
	}
	e.Kick()
	return op, nil
}

// StoreTx is Store inside the caller's catalog transaction, so an import can insert the asset
// row and its store operation atomically. Call Kick after the transaction has committed: the
// executor finds the new operation then (if the transaction rolled back there is none).
func (e *Engine) StoreTx(tx *catalog.Tx, assetID int64) (Op, error) {
	op, _, err := e.insertStore(tx, assetID, "")
	return op, err
}

// StoreInbox is the hand-off of WP-B5's import (ingest.Storer; see Storer for the adapter with
// exactly that method set): it queues the store operation of an asset whose verified copy is
// the file inboxPath, STATE/inbox/<import_id>/<sha>.<ext>, and returns as soon as the operation
// row is durable; it does not wait for the copy to the working root. From then on the inbox
// file belongs to the engine: the operation's last step adopts it into the cache (or removes it
// when the cache has no room), which is what drains the inbox.
//
// It is idempotent per asset, at every point of the operation's life: a second call while the
// operation is live returns that operation, and a call after the asset was stored (the
// operation finished, or recovery created and finished it while the import was down) returns
// nil with the finished operation, or a zero Op when its row has been pruned. Unlike Store it
// takes the file name from the caller instead of deriving it from the asset's name, so a name
// the import cleaned (a trailing space after the extension) cannot point it at the wrong file.
//
// Errors: *NotFoundError (asset); *ConflictError when inboxPath is not `<import>/<sha>.<ext>`
// below the inbox of this engine with the asset's SHA-256, or the file is not there (the
// hand-off stays pending on the import's side and nothing is queued).
func (e *Engine) StoreInbox(ctx context.Context, assetID int64, inboxPath string) (Op, error) {
	rel, err := e.inboxRel(inboxPath)
	if err != nil {
		return Op{}, err
	}
	var op Op
	created := false
	err = e.cat.Update(ctx, func(tx *catalog.Tx) error {
		conn := tx.Conn()
		op, created = Op{}, false
		a, err := loadAsset(conn, assetID)
		if errors.Is(err, errNoAsset) {
			return &NotFoundError{What: "asset", IDs: []int64{assetID}}
		}
		if err != nil {
			return err
		}
		if base := path.Base(rel); !strings.HasPrefix(base, hex.EncodeToString(a.SHA[:])+".") {
			return &ConflictError{Message: fmt.Sprintf("inbox file %s is not named by the SHA-256 of asset %d", rel, assetID), IDs: []int64{assetID}}
		}
		if a.Tier != "" {
			// Stored already: the hand-off happened. Give the operation back when it is still
			// on record.
			id, err := conn.QueryInt64("SELECT id FROM ops WHERE asset_id = ? AND kind = 'store' ORDER BY id DESC LIMIT 1", assetID)
			if err == sqlite.ErrNoRows {
				return nil
			}
			if err != nil {
				return err
			}
			op, err = loadOp(conn, id)
			return err
		}
		op, created, err = e.insertStore(tx, assetID, rel)
		return err
	})
	if err != nil {
		return Op{}, err
	}
	if created {
		e.Kick()
	}
	return op, nil
}

// Storer is the engine as WP-B5 sees it: its method set is ingest.Storer
// (Store(ctx, assetID, inboxPath) error), matched structurally so that neither package imports
// the other. WP-C4 passes eng.Storer() as ingest.Config.Storer.
type Storer struct{ e *Engine }

// Storer returns the hand-off adapter for the import (ingest.Config.Storer).
func (e *Engine) Storer() Storer { return Storer{e} }

// Store is Engine.StoreInbox without the operation record.
func (s Storer) Store(ctx context.Context, assetID int64, inboxPath string) error {
	_, err := s.e.StoreInbox(ctx, assetID, inboxPath)
	return err
}

// inboxRel turns the absolute path of an inbox file into its path below the inbox
// (`<import-id>/<name>`, forward slashes).
func (e *Engine) inboxRel(p string) (string, error) {
	rel, err := filepath.Rel(e.inbox, filepath.Clean(p))
	if err == nil {
		rel = filepath.ToSlash(rel)
		if parts := strings.Split(rel, "/"); len(parts) == 2 && parts[0] != ".." && parts[0] != "." && parts[0] != "tmp" && parts[1] != "" {
			return rel, nil
		}
	}
	return "", &ConflictError{Message: fmt.Sprintf("%s is not a file <import-id>/<sha>.<ext> below the inbox %s", p, e.inbox)}
}

// findInbox returns the path below the inbox of the asset's inbox copy when the caller did not
// name it (Store, recovery): the name InboxRel gives, or, when no such file exists, the one
// file `<sha>.<ext>` of the asset's import. The two differ only when the import cleaned the
// asset's name in a way that changed its extension (the inbox file keeps the source's).
func (e *Engine) findInbox(a *asset) string {
	sha := hex.EncodeToString(a.SHA[:])
	rel := InboxRel(a.ImportID, sha, a.Name)
	if _, err := os.Lstat(filepath.Join(e.inbox, filepath.FromSlash(rel))); err == nil {
		return rel
	}
	ents, err := os.ReadDir(filepath.Join(e.inbox, a.ImportID))
	if err != nil {
		return rel
	}
	for _, ent := range ents {
		if ent.Type().IsRegular() && strings.HasPrefix(ent.Name(), sha+".") {
			return a.ImportID + "/" + ent.Name()
		}
	}
	return rel
}

// insertStore creates the store operation of an asset, or returns its live one. src is the
// path of the inbox copy below the inbox; "" finds it from the asset row (findInbox).
func (e *Engine) insertStore(tx *catalog.Tx, assetID int64, src string) (Op, bool, error) {
	conn := tx.Conn()
	a, err := loadAsset(conn, assetID)
	if errors.Is(err, errNoAsset) {
		return Op{}, false, &NotFoundError{What: "asset", IDs: []int64{assetID}}
	}
	if err != nil {
		return Op{}, false, err
	}
	if a.Tier != "" {
		return Op{}, false, &ConflictError{Message: fmt.Sprintf("asset %d is already stored in the %s tier", assetID, a.Tier), IDs: []int64{assetID}}
	}
	if id, err := conn.QueryInt64("SELECT id FROM ops WHERE asset_id = ? AND kind = 'store' AND state IN "+liveStatesSQL+" ORDER BY id LIMIT 1", assetID); err == nil {
		op, err := loadOp(conn, id)
		return op, false, err
	} else if err != sqlite.ErrNoRows {
		return Op{}, false, err
	}
	if src == "" {
		if a.ImportID == "" {
			return Op{}, false, &ConflictError{Message: fmt.Sprintf("asset %d has no import_id, so its inbox file cannot be found", assetID), IDs: []int64{assetID}}
		}
		src = e.findInbox(&a)
	} else if _, err := os.Lstat(filepath.Join(e.inbox, filepath.FromSlash(src))); err != nil {
		return Op{}, false, &ConflictError{Message: fmt.Sprintf("the inbox copy %s of asset %d is not there: %v", src, assetID, err), IDs: []int64{assetID}}
	}
	now := catalog.FormatTime(tx.Now())
	if err := conn.Exec(`INSERT INTO ops(batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state, bytes, created_at, updated_at)
		VALUES(NULL, 'store', ?, 'inbox', ?, 'working', ?, ?, 'queued', ?, ?, ?)`,
		assetID, src, a.WantPath, StepMkdir, a.Size, now, now); err != nil {
		return Op{}, false, err
	}
	op, err := loadOp(conn, conn.LastInsertRowID())
	return op, true, err
}

// syncNew brings operations that were committed outside the executor's own writes (StoreTx)
// into the live index. Operation ids grow with every commit (the catalog has one writer), so
// only the rows above the highest id seen so far are read.
func (e *Engine) syncNew() {
	// One sync at a time, and a caller that finds the flag already taken waits here until
	// that sync has filled the index: "no sync needed" then really means "the index is
	// complete" (WaitIdle depends on it).
	e.syncMu.Lock()
	defer e.syncMu.Unlock()
	e.mu.Lock()
	need, seen := e.needSync, e.maxSeen
	e.needSync = false
	e.mu.Unlock()
	if !need {
		return
	}
	var ops []Op
	var top int64
	err := e.cat.View(bg, func(conn *sqlite.Conn) error {
		var err error
		if top, err = conn.QueryInt64("SELECT ifnull(max(id), 0) FROM ops"); err != nil {
			return err
		}
		if top < seen {
			seen = 0 // old rows were pruned and their ids may be used again
		}
		ops, err = queryOps(conn, "SELECT "+opCols+" FROM ops o WHERE o.id > ? AND o.state IN "+liveStatesSQL+" ORDER BY o.id", seen)
		return err
	})
	if err != nil {
		e.logf("storage: loading new operations: %v", err)
		e.mu.Lock()
		e.needSync = true
		e.mu.Unlock()
		return
	}
	added := e.adopt(ops)
	e.mu.Lock()
	e.maxSeen = top
	e.mu.Unlock()
	for i := range added {
		e.pub.Publish(events.Op(added[i]))
	}
	if len(added) > 0 {
		e.notify()
	}
}

// adopt puts operations into the live index unless it already follows them, and returns the
// ones it added.
func (e *Engine) adopt(ops []Op) []Op {
	var added []Op
	e.mu.Lock()
	defer e.mu.Unlock()
	for i := range ops {
		id := ops[i].ID
		if id > e.maxSeen {
			e.maxSeen = id
		}
		// An id that a worker still holds is added all the same: a failed operation can be
		// retried while its worker is still winding down, and the dispatcher leaves it alone
		// until that worker is gone. A stale row for an operation that has ended meanwhile is
		// harmless: the worker that picks it up reads the catalog and drops it.
		if _, ok := e.index.ops[id]; ok || !isLive(ops[i].State) {
			continue
		}
		e.index.put(&ops[i])
		added = append(added, ops[i])
	}
	return added
}

// ---- apply ----------------------------------------------------------------------------------

// Batch is one applied plan (the batches table).
type Batch struct {
	ID         int64         `json:"batch_id"`
	PlanID     string        `json:"plan_id"`
	Kinds      []string      `json:"kinds"`
	CreatedAt  time.Time     `json:"created_at"`
	FinishedAt *time.Time    `json:"finished_at"`
	Summary    *BatchSummary `json:"summary"`
}

// BatchSummary is the job result of POST /api/storage/apply (docs/API.md 8.3): the operations
// of a batch by state. Queued counts operations that wait for the release phase of the batch
// (or for a worker); Cancelled those cancelled with the batch.
type BatchSummary struct {
	BatchID   int64                `json:"batch_id"`
	Ops       int64                `json:"ops"`
	Done      int64                `json:"done"`
	Failed    int64                `json:"failed"`
	Blocked   int64                `json:"blocked"`
	Skipped   int64                `json:"skipped"`
	Retrying  int64                `json:"retrying"`
	Cancelled int64                `json:"cancelled"`
	Queued    int64                `json:"queued"`
	Running   int64                `json:"running"`
	Bytes     int64                `json:"bytes"`
	ByKind    map[string]KindCount `json:"by_kind"`

	bytesTotal int64
}

// KindCount is the per-kind part of a BatchSummary.
type KindCount struct {
	Done   int64 `json:"done"`
	Failed int64 `json:"failed"`
}

// Apply turns the reviewed plan into one batch (STORAGE.md 7.4). The diff is computed again
// inside the transaction that creates the batch: if its id is not planID nothing starts and
// the error is a *StaleError. kinds selects groups; nil means every group that is not held.
// Naming "demote" is the explicit approval of the demotions (7.5).
//
// The batch's operations are durable when Apply returns and the executor starts on them at
// once; operations whose root is not online are created `blocked`. Use RunBatch to follow the
// batch (as a job), or ApplyJob for both in one call.
func (e *Engine) Apply(ctx context.Context, planID string, kinds []string) (Batch, error) {
	for _, k := range kinds {
		if groupIndex(k) < 0 {
			return Batch{}, &KindsError{Kind: k}
		}
	}
	env := e.planEnv(true)
	var b Batch
	var ops []Op
	err := e.cat.Update(ctx, func(tx *catalog.Tx) error {
		ops = ops[:0]
		conn := tx.Conn()
		p, err := computePlan(conn, env)
		if err != nil {
			return err
		}
		if p.ID != planID {
			return &StaleError{CurrentPlanID: p.ID}
		}
		if err := absorbNoopSidecars(conn, p.noop); err != nil {
			return err
		}
		sel := kinds
		if sel == nil {
			sel = p.DefaultKinds()
		}
		want := map[string]bool{}
		for _, k := range sel {
			want[k] = true
		}
		var names []string
		for _, k := range PlanKinds {
			if want[k] {
				names = append(names, k)
			}
		}
		var items []Item
		for _, it := range p.items {
			if want[it.Kind] {
				items = append(items, it)
			}
		}
		if len(items) == 0 {
			return ErrPlanEmpty
		}
		now := catalog.FormatTime(tx.Now())
		kj, _ := json.Marshal(names)
		if err := conn.Exec("INSERT INTO batches(plan_id, kind, kinds, created_at, applied_at) VALUES(?, 'sync', ?, ?, ?)",
			planID, string(kj), now, now); err != nil {
			return err
		}
		b = Batch{ID: conn.LastInsertRowID(), PlanID: planID, Kinds: names, CreatedAt: tx.Now().UTC().Truncate(time.Second)}
		for _, it := range items {
			state := StateQueued
			var lastErr any
			if it.Blocked != nil {
				state = StateBlocked
				lastErr = errorJSON(&OpError{Code: CodeRootOffline, Message: "the root this operation needs is not online"})
			}
			var srcRoot, src any
			if it.Src != nil {
				srcRoot, src = it.Src.Root, it.Src.Path
			}
			if err := conn.Exec(`INSERT INTO ops(batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state, last_error, bytes, created_at, updated_at)
				VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)`, b.ID, it.Kind, it.AssetID, srcRoot, src, it.Dst.Root, it.Dst.Path,
				Steps[it.Kind][0], state, lastErr, it.Size, now, now); err != nil {
				return err
			}
		}
		ops, err = queryOps(conn, "SELECT "+opCols+" FROM ops o WHERE o.batch_id = ? ORDER BY o.id", b.ID)
		return err
	})
	if err != nil {
		return Batch{}, err
	}
	for _, op := range e.adopt(ops) {
		e.pub.Publish(events.Op(op))
	}
	e.notify()
	e.kick()
	return b, nil
}

// ApplyResult is what POST /api/storage/apply answers: 202 {"job_id", "batch_id"}.
type ApplyResult struct {
	JobID   string `json:"job_id"`
	BatchID int64  `json:"batch_id"`
}

// ApplyJob is Apply plus the storage_apply job that follows the batch. With no job manager
// configured the batch runs without a job and JobID is empty. Errors: those of Apply, and
// *jobs.RunningError when an apply job is unfinished (409 job_running).
func (e *Engine) ApplyJob(ctx context.Context, planID string, kinds []string) (ApplyResult, error) {
	e.applyMu.Lock()
	defer e.applyMu.Unlock()
	if e.cfg.Jobs != nil {
		if j, ok := e.cfg.Jobs.Running(jobs.KindStorageApply); ok {
			return ApplyResult{}, &jobs.RunningError{Kind: jobs.KindStorageApply, JobID: j.ID}
		}
	}
	b, err := e.Apply(ctx, planID, kinds)
	if err != nil {
		return ApplyResult{}, err
	}
	return e.followBatch(b)
}

// followBatch makes b the batch being applied and starts the storage_apply job that follows
// it (RunBatch). The caller holds applyMu.
func (e *Engine) followBatch(b Batch) (ApplyResult, error) {
	res := ApplyResult{BatchID: b.ID}
	// The batch is "the batch being applied" from this moment, not from the moment its job
	// goroutine gets to run: a plan read right after this call reports it in in_flight.
	e.mu.Lock()
	e.current = b.ID
	e.mu.Unlock()
	if e.cfg.Jobs == nil {
		e.wg.Add(1)
		go func() {
			defer e.wg.Done()
			_, _ = e.RunBatch(e.ctx, b.ID, nil)
		}()
		return res, nil
	}
	j, err := e.cfg.Jobs.Start(jobs.KindStorageApply, func(ctx context.Context, t *jobs.Task) (any, error) {
		t.SetUnit(jobs.UnitFiles)
		sum, err := e.RunBatch(ctx, b.ID, t)
		return sum, err
	})
	if err != nil {
		// The batch exists and runs anyway; only the job could not be created.
		e.mu.Lock()
		if e.current == b.ID {
			e.current = 0
		}
		e.mu.Unlock()
		return res, err
	}
	res.JobID = j.ID
	return res, nil
}

// ApproveDemotions applies the held demotions of the reviewed plan: Apply with the one kind
// "demote" (STORAGE.md 7.5).
func (e *Engine) ApproveDemotions(ctx context.Context, planID string) (ApplyResult, error) {
	return e.ApplyJob(ctx, planID, []string{KindDemote})
}

// RunBatch follows a batch until none of its operations can make progress now: each one is
// done, failed, skipped, cancelled, blocked, retrying, or waits for the release phase behind a
// blocked or retrying copy (docs/API.md 8.3). Those keep their place in ops and finish later,
// release phase included, without a job. It is the body of the storage_apply job: t (may be
// nil) gets the progress, a `batch` event goes out once a second and at the end, and the
// returned summary is the job result.
//
// Cancelling ctx cancels the batch (CancelBatch): operations that have not started end as
// `cancelled`, operations in flight finish, nothing is rolled back. A daemon shutdown is not a
// cancel: the batch stays as it is and resumes at the next Start.
func (e *Engine) RunBatch(ctx context.Context, batchID int64, t *jobs.Task) (BatchSummary, error) {
	if _, err := e.Batch(ctx, batchID); err != nil {
		return BatchSummary{}, err
	}
	e.mu.Lock()
	e.current = batchID
	e.mu.Unlock()
	defer func() {
		e.mu.Lock()
		if e.current == batchID {
			e.current = 0
		}
		e.mu.Unlock()
	}()
	var jobID *string
	if t != nil {
		id := t.ID()
		jobID = &id
	}
	e.kick()
	tick := time.NewTicker(time.Second)
	defer tick.Stop()
	report := func() (BatchSummary, error) {
		sum, err := e.batchSummary(bg, batchID)
		if err != nil {
			return sum, err
		}
		terminal := sum.Done + sum.Failed + sum.Skipped + sum.Cancelled
		if t != nil {
			t.Progress(terminal, sum.Ops, "")
		}
		e.pub.Publish(events.Batch(events.BatchData{BatchID: batchID, JobID: jobID, Total: sum.Ops, Done: sum.Done,
			Failed: sum.Failed, Running: sum.Running, Retrying: sum.Retrying, Blocked: sum.Blocked, BytesDone: sum.Bytes,
			BytesTotal: sum.bytesTotal, Phase: e.batchPhase(batchID)}))
		return sum, nil
	}
	if _, err := report(); err != nil {
		return BatchSummary{}, err
	}
	var cancelErr error
	done := ctx.Done()
	for {
		ch := e.changedCh()
		if !e.batchBusy(batchID) {
			sum, err := report()
			if err != nil {
				return sum, err
			}
			if t != nil {
				t.Infof("batch %d: %d of %d operations done, %d failed, %d blocked, %d retrying, %d skipped, %d cancelled",
					batchID, sum.Done, sum.Ops, sum.Failed, sum.Blocked, sum.Retrying, sum.Skipped, sum.Cancelled)
			}
			e.saveSummary(batchID, sum)
			return sum, cancelErr
		}
		select {
		case <-done:
			done = nil
			if errors.Is(context.Cause(ctx), jobs.ErrShutdown) {
				sum, _ := e.batchSummary(bg, batchID)
				return sum, ctx.Err()
			}
			cancelErr = ctx.Err()
			if _, err := e.CancelBatch(bg, batchID); err != nil {
				e.logf("storage: cancelling batch %d: %v", batchID, err)
			}
		case <-e.ctx.Done():
			sum, _ := e.batchSummary(bg, batchID)
			return sum, ErrClosed
		case <-ch:
		case <-tick.C:
			if _, err := report(); err != nil {
				return BatchSummary{}, err
			}
		}
	}
}

// batchBusy reports whether an operation of the batch is in flight or could start now.
func (e *Engine) batchBusy(batch int64) bool {
	e.syncNew()
	e.mu.Lock()
	defer e.mu.Unlock()
	p := e.scanLocked(e.clock.Now())
	for _, id := range p.run {
		if l := e.index.ops[id]; l != nil && l.batch == batch {
			return true
		}
	}
	for id := range e.active {
		if l := e.index.ops[id]; l != nil && l.batch == batch {
			return true
		}
	}
	return false
}

func (e *Engine) batchPhase(batch int64) string {
	e.mu.Lock()
	defer e.mu.Unlock()
	phase := "done"
	e.index.each(func(l *liveOp) {
		if l.batch != batch {
			return
		}
		if isPhase2(l.kind, l.step) {
			if phase == "done" {
				phase = "release"
			}
		} else {
			phase = "copy"
		}
	})
	return phase
}

func (e *Engine) batchSummary(ctx context.Context, batch int64) (BatchSummary, error) {
	sum := BatchSummary{BatchID: batch, ByKind: map[string]KindCount{}}
	err := e.cat.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT kind, state, count(*), ifnull(sum(bytes), 0) FROM ops WHERE batch_id = ? GROUP BY kind, state", batch)
		defer rows.Close()
		for rows.Next() {
			kind, state, n, bytes := rows.Text(0), rows.Text(1), rows.Int64(2), rows.Int64(3)
			sum.Ops += n
			sum.bytesTotal += bytes
			kc := sum.ByKind[kind]
			switch state {
			case StateDone:
				sum.Done += n
				sum.Bytes += bytes
				kc.Done += n
			case StateFailed:
				sum.Failed += n
				kc.Failed += n
			case StateBlocked:
				sum.Blocked += n
			case StateSkipped:
				sum.Skipped += n
			case StateRetrying:
				sum.Retrying += n
			case StateCancelled:
				sum.Cancelled += n
			case StateQueued:
				sum.Queued += n
			case StateRunning:
				sum.Running += n
			}
			sum.ByKind[kind] = kc
		}
		return rows.Err()
	})
	return sum, err
}

// saveSummary records the counts of a batch and, when it has no live operation left, closes it.
// It reports whether this call closed it; a batch is closed once, and Config.AfterBatch is
// called then.
func (e *Engine) saveSummary(batch int64, sum BatchSummary) (closed bool) {
	live := sum.Queued + sum.Running + sum.Retrying + sum.Blocked
	sj, _ := json.Marshal(sum)
	err := e.cat.Update(bg, func(tx *catalog.Tx) error {
		conn := tx.Conn()
		closed = false
		if live == 0 {
			n, err := conn.ExecChanges("UPDATE batches SET finished_at = ? WHERE id = ? AND finished_at IS NULL", catalog.FormatTime(tx.Now()), batch)
			if err != nil {
				return err
			}
			closed = n > 0
		}
		return conn.Exec("UPDATE batches SET summary = ? WHERE id = ?", string(sj), batch)
	})
	if err != nil {
		e.logf("storage: batch %d summary: %v", batch, err)
		return false
	}
	if closed && e.cfg.AfterBatch != nil {
		e.cfg.AfterBatch(batch, sum)
	}
	return closed
}

// settleBatch closes a batch when its last operation has ended.
func (e *Engine) settleBatch(batch int64) {
	e.mu.Lock()
	live := false
	e.index.each(func(l *liveOp) {
		if l.batch == batch {
			live = true
		}
	})
	e.mu.Unlock()
	if live {
		return
	}
	sum, err := e.batchSummary(bg, batch)
	if err != nil {
		e.logf("storage: batch %d summary: %v", batch, err)
		return
	}
	e.saveSummary(batch, sum)
	e.mu.Lock()
	delete(e.cancelled, batch)
	e.mu.Unlock()
	e.pub.Publish(events.Batch(events.BatchData{BatchID: batch, Total: sum.Ops, Done: sum.Done, Failed: sum.Failed,
		Retrying: sum.Retrying, Blocked: sum.Blocked, BytesDone: sum.Bytes, BytesTotal: sum.bytesTotal, Phase: "done"}))
}

// CancelBatch cancels a batch cleanly: every operation of it that is waiting and has done
// nothing the catalog would have to follow ends as `cancelled`; operations in flight finish
// what they are doing (and are cancelled instead of waiting, if they would have to wait before
// their commit point); an operation past its commit point always finishes, release phase
// included. Nothing is rolled back and nothing is lost. It returns the number cancelled now.
func (e *Engine) CancelBatch(ctx context.Context, batchID int64) (int, error) {
	if _, err := e.Batch(ctx, batchID); err != nil {
		return 0, err
	}
	e.syncNew()
	e.mu.Lock()
	e.cancelled[batchID] = true
	var ids []int64
	e.index.each(func(l *liveOp) {
		if l.batch == batchID && !e.active[l.id] && cancellable(l.kind, l.step) {
			ids = append(ids, l.id)
		}
	})
	for _, id := range ids {
		e.active[id] = true
	}
	e.mu.Unlock()
	if len(ids) > 0 {
		e.bulkState(ids, StateCancelled, &OpError{Code: CodeCancelled, Message: "the batch was cancelled"})
		for _, id := range ids {
			e.releasePin(id)
		}
	}
	e.settleBatch(batchID)
	e.kick()
	return len(ids), nil
}

// retryStep is the step a failed operation starts again at: its first step while it has done
// nothing the catalog would have to follow (every step is idempotent, and the first step asks
// again whether the operation is still wanted), otherwise the step that failed.
func retryStep(op *Op, a *asset) string {
	first := kindSteps(op.Kind)[0]
	switch op.Kind {
	case KindStore:
		if a == nil || a.Tier == "" {
			return first
		}
	case KindPromote, KindDemote:
		if !op.detail.Committed {
			return first
		}
	case KindMove, KindTrash:
		if !op.detail.Renamed {
			return first
		}
	case KindSidecarPut:
		if op.Step != StepCommit {
			return first
		}
	default:
		// The repair kinds: every step checks first whether its effect exists, and the first
		// step asks again whether the repair is still wanted.
		return first
	}
	return op.Step
}

// RetryOps puts failed operations back in the queue (POST /api/storage/ops/retry): the given
// ids, or with allFailed every failed operation. Nothing changes on an error: *NotFoundError
// for an unknown id, *ConflictError listing the ids that are not `failed` or whose asset has a
// live operation by now.
func (e *Engine) RetryOps(ctx context.Context, ids []int64, allFailed bool) (int, error) {
	var ops []Op
	err := e.cat.Update(ctx, func(tx *catalog.Tx) error {
		ops = ops[:0]
		conn := tx.Conn()
		if allFailed {
			rows := conn.Query(`SELECT o.id FROM ops o WHERE o.state = 'failed' AND o.kind IN ('store','promote','demote','move','sidecar_put','trash','restore','adopt','forget','remove_part','release_duplicate')
				AND NOT EXISTS (SELECT 1 FROM assets a WHERE a.id = o.asset_id AND a.live_ops > 0) ORDER BY o.id`)
			ids = ids[:0]
			for rows.Next() {
				ids = append(ids, rows.Int64(0))
			}
			if err := rows.Err(); err != nil {
				return err
			}
		}
		var missing, conflict []int64
		seenAsset := map[int64]bool{}
		type item struct {
			op Op
			a  *asset
		}
		var list []item
		for _, id := range ids {
			op, err := loadOp(conn, id)
			if errors.Is(err, ErrNotFound) {
				missing = append(missing, id)
				continue
			}
			if err != nil {
				return err
			}
			if op.State != StateFailed || kindSteps(op.Kind) == nil {
				conflict = append(conflict, id)
				continue
			}
			var ap *asset
			if a, err := loadAsset(conn, op.assetID()); err == nil {
				ap = &a
				if a.LiveOps > 0 || seenAsset[a.ID] {
					conflict = append(conflict, id)
					continue
				}
				seenAsset[a.ID] = true
			} else if !errors.Is(err, errNoAsset) {
				return err
			}
			list = append(list, item{op, ap})
		}
		if len(missing) > 0 {
			return &NotFoundError{What: "op", IDs: missing}
		}
		if len(conflict) > 0 {
			return &ConflictError{Message: "these operations are not failed, or their asset has a live operation", IDs: conflict}
		}
		now := catalog.FormatTime(tx.Now())
		for _, it := range list {
			step := retryStep(&it.op, it.a)
			d := it.op.detail
			if step == kindSteps(it.op.Kind)[0] {
				d = opDetail{}
			}
			if err := conn.Exec(`UPDATE ops SET state = 'queued', step = ?, attempts = 0, last_error = NULL, next_try_at = NULL,
				detail = ?, updated_at = ? WHERE id = ? AND state = 'failed'`, step, detailJSON(d), now, it.op.ID); err != nil {
				return err
			}
			if it.op.BatchID != nil {
				if err := conn.Exec("UPDATE batches SET finished_at = NULL WHERE id = ?", *it.op.BatchID); err != nil {
					return err
				}
			}
			op, err := loadOp(conn, it.op.ID)
			if err != nil {
				return err
			}
			ops = append(ops, op)
		}
		return nil
	})
	if err != nil {
		return 0, err
	}
	for _, op := range e.adopt(ops) {
		e.pub.Publish(events.Op(op))
	}
	e.notify()
	e.kick()
	return len(ops), nil
}

// ---- listing --------------------------------------------------------------------------------

// OpFilter selects operations for ListOps (GET /api/storage/ops). Empty fields select all.
type OpFilter struct {
	States []string
	Kinds  []string
	Batch  int64 // 0: any
	Asset  int64 // 0: any
	After  int64 // cursor: only ids below it (0: from the newest)
	Limit  int   // default 200
}

// ListOps returns operations newest first (id descending) and the cursor of the next page, or
// 0 when there is none.
func (e *Engine) ListOps(ctx context.Context, f OpFilter) ([]Op, int64, error) {
	if f.Limit <= 0 {
		f.Limit = 200
	}
	var where []string
	var args []any
	in := func(col string, vals []string) {
		if len(vals) == 0 {
			return
		}
		where = append(where, col+" IN ("+strings.TrimSuffix(strings.Repeat("?,", len(vals)), ",")+")")
		for _, v := range vals {
			args = append(args, v)
		}
	}
	in("o.state", f.States)
	in("o.kind", f.Kinds)
	if f.Batch != 0 {
		where = append(where, "o.batch_id = ?")
		args = append(args, f.Batch)
	}
	if f.Asset != 0 {
		where = append(where, "o.asset_id = ?")
		args = append(args, f.Asset)
	}
	if f.After > 0 {
		where = append(where, "o.id < ?")
		args = append(args, f.After)
	}
	q := "SELECT " + opCols + " FROM ops o"
	if len(where) > 0 {
		q += " WHERE " + strings.Join(where, " AND ")
	}
	q += " ORDER BY o.id DESC LIMIT ?"
	args = append(args, f.Limit+1)
	var ops []Op
	err := e.cat.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		ops, err = queryOps(conn, q, args...)
		return err
	})
	if err != nil {
		return nil, 0, err
	}
	var next int64
	if len(ops) > f.Limit {
		ops = ops[:f.Limit]
		next = ops[len(ops)-1].ID
	}
	return ops, next, nil
}

// Op returns one operation (*NotFoundError when it does not exist).
func (e *Engine) Op(ctx context.Context, id int64) (Op, error) {
	var op Op
	err := e.cat.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		op, err = loadOp(conn, id)
		return err
	})
	return op, err
}

// OpCounts counts the non-terminal and the failed operations by state: the `counts` member of
// GET /api/storage/ops, with the keys queued, running, retrying, blocked and failed.
func (e *Engine) OpCounts(ctx context.Context) (map[string]int64, error) {
	out := map[string]int64{StateQueued: 0, StateRunning: 0, StateRetrying: 0, StateBlocked: 0, StateFailed: 0}
	err := e.cat.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT state, count(*) FROM ops WHERE state IN ('queued','running','retrying','blocked','failed') GROUP BY state")
		defer rows.Close()
		for rows.Next() {
			out[rows.Text(0)] = rows.Int64(1)
		}
		return rows.Err()
	})
	return out, err
}

func scanBatch(r *sqlite.Rows) Batch {
	b := Batch{ID: r.Int64(0), PlanID: r.Text(1)}
	_ = json.Unmarshal([]byte(r.Text(2)), &b.Kinds)
	b.CreatedAt, _ = catalog.ParseTime(r.Text(3))
	if !r.IsNull(4) {
		if t, err := catalog.ParseTime(r.Text(4)); err == nil {
			b.FinishedAt = &t
		}
	}
	if !r.IsNull(5) {
		var s BatchSummary
		if json.Unmarshal([]byte(r.Text(5)), &s) == nil {
			b.Summary = &s
		}
	}
	return b
}

const batchCols = "id, plan_id, kinds, created_at, finished_at, summary"

// Batch returns one batch (*NotFoundError when it does not exist).
func (e *Engine) Batch(ctx context.Context, id int64) (Batch, error) {
	var b Batch
	err := e.cat.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT "+batchCols+" FROM batches WHERE id = ?", id)
		defer rows.Close()
		if !rows.Next() {
			if err := rows.Err(); err != nil {
				return err
			}
			return &NotFoundError{What: "batch", IDs: []int64{id}}
		}
		b = scanBatch(rows)
		return rows.Close()
	})
	return b, err
}

// ListBatches returns the newest batches first (limit 0: 50).
func (e *Engine) ListBatches(ctx context.Context, limit int) ([]Batch, error) {
	if limit <= 0 {
		limit = 50
	}
	var out []Batch
	err := e.cat.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT "+batchCols+" FROM batches ORDER BY id DESC LIMIT ?", limit)
		defer rows.Close()
		for rows.Next() {
			out = append(out, scanBatch(rows))
		}
		return rows.Err()
	})
	return out, err
}

// Status is what GET /api/status needs from storage.
type Status struct {
	PlanID        string   `json:"plan_id"`
	PendingOps    int64    `json:"pending_ops"` // the plan's operations plus the live rows of ops
	HeldDemotions int64    `json:"held_demotions"`
	InFlight      InFlight `json:"in_flight"`
}

// Status computes the plan and returns its headline numbers.
func (e *Engine) Status(ctx context.Context) (Status, error) {
	p, err := e.Plan(ctx)
	if err != nil {
		return Status{}, err
	}
	return Status{PlanID: p.ID, PendingOps: p.Totals.Count + p.InFlight.Store + p.InFlight.Ops,
		HeldDemotions: p.HeldDemotions(), InFlight: p.InFlight}, nil
}

// OpRetention is how long finished operations are kept (docs/API.md 8.4).
const OpRetention = 30 * 24 * time.Hour

// Prune deletes the operations that ended more than OpRetention ago and the batches left
// without operations. Failed operations are kept: they need the owner.
func (e *Engine) Prune(ctx context.Context) (int64, error) {
	var n int64
	err := e.cat.Update(ctx, func(tx *catalog.Tx) error {
		cut := catalog.FormatTime(tx.Now().Add(-OpRetention))
		var err error
		if n, err = tx.Conn().ExecChanges("DELETE FROM ops WHERE state IN ('done','skipped','cancelled') AND updated_at < ?", cut); err != nil {
			return err
		}
		return tx.Conn().Exec(`DELETE FROM batches WHERE finished_at IS NOT NULL AND finished_at < ?
			AND NOT EXISTS (SELECT 1 FROM ops o WHERE o.batch_id = batches.id)`, cut)
	})
	return n, err
}

// ---- waiting (tests, tools, the gate worker) ------------------------------------------------

// WaitIdle blocks until no operation is live: every one has ended.
func (e *Engine) WaitIdle(ctx context.Context) error {
	return e.waitFor(ctx, func() bool {
		e.syncNew()
		e.mu.Lock()
		defer e.mu.Unlock()
		return len(e.index.ops) == 0 && len(e.active) == 0 && !e.needSync
	})
}

// WaitSettled blocks until the engine can do nothing more now: no operation is in flight and
// none could start. Operations may still be blocked, retrying or waiting behind those.
func (e *Engine) WaitSettled(ctx context.Context) error {
	return e.waitFor(ctx, func() bool {
		e.syncNew()
		e.mu.Lock()
		defer e.mu.Unlock()
		p := e.candidatesLocked(e.clock.Now(), 1)
		return len(e.active) == 0 && len(p.run) == 0 && len(p.block) == 0
	})
}

func (e *Engine) waitFor(ctx context.Context, ok func() bool) error {
	for {
		ch := e.changedCh()
		if ok() {
			return nil
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-e.ctx.Done():
			return ErrClosed
		case <-ch:
		case <-time.After(50 * time.Millisecond):
		}
	}
}
