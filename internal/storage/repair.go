package storage

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// The repair kinds of a verify plan (STORAGE.md 11, docs/API.md 8.6). WP-B7 (internal/reconcile)
// finds what needs repair and stores the plan; the engine runs the repairs as operations like
// any other, so the replay rule, the blocked state of an offline root, the retries, the batch
// and its job, and the crash matrix cover them too. A repair never deletes or overwrites an
// original that the catalog cannot account for: a bad copy is moved into the root's trash, a
// duplicate is removed only after both it and the copy the catalog records hash to the asset.
const (
	KindRestore          = "restore"
	KindAdopt            = "adopt"
	KindForget           = "forget"
	KindRemovePart       = "remove_part"
	KindReleaseDuplicate = "release_duplicate"
)

// RepairKinds are the groups of a repair plan, in the order of docs/API.md 8.2.
var RepairKinds = []string{KindRestore, KindAdopt, KindForget, KindRemovePart, KindReleaseDuplicate}

// Step names of the repair kinds (besides the shared ones).
const (
	StepCheck = "check"
	StepAdopt = "adopt"
)

// RepairSteps lists the steps of every repair kind in the order they run (Steps has the kinds
// of the normal plan). Every step first checks whether its effect already exists, as for those.
//
//	restore            local → check → put → verify → COMMIT
//	forget             check → COMMIT (the asset row is deleted)
//	adopt              check → adopt (the Adopter's catalog transaction is the commit)
//	remove_part        remove
//	release_duplicate  verify → check → release
var RepairSteps = map[string][]string{
	KindRestore:          {StepLocal, StepCheck, StepPut, StepVerify, StepCommit},
	KindForget:           {StepCheck, StepCommit},
	KindAdopt:            {StepCheck, StepAdopt},
	KindRemovePart:       {StepRemove},
	KindReleaseDuplicate: {StepVerify, StepCheck, StepRelease},
}

// kindSteps returns the steps of any kind, normal or repair (nil for an unknown kind).
func kindSteps(kind string) []string {
	if s, ok := Steps[kind]; ok {
		return s
	}
	return RepairSteps[kind]
}

// IsRepairKind reports whether kind is one of RepairKinds.
func IsRepairKind(kind string) bool {
	for _, k := range RepairKinds {
		if k == kind {
			return true
		}
	}
	return false
}

// Adopter catalogues a file found on a tier root (the adopt repair, STORAGE.md 11; WP-B7's add in
// place). role and rel name the file. assetID is 0 for a file the catalog does not know; for a
// known asset whose recorded copy is missing it is that asset, and the adopter checks that the
// file hashes to it before it records the file as the asset's copy. It returns the asset the file
// belongs to now (0 when it was not catalogued, for example a zero-length file or a duplicate).
//
// It must be idempotent: the operation replays it after a crash, so a file that is already
// catalogued at role:rel is success. Errors from fsx keep their class (offline parks the
// operation as blocked, retryable retries); use Permanent for a refusal that a retry cannot
// change.
type Adopter func(ctx context.Context, role, rel string, assetID int64) (int64, error)

// SetAdopter installs the function that runs the adopt repairs. Without one they fail.
func (e *Engine) SetAdopter(fn Adopter) {
	e.mu.Lock()
	e.adopter = fn
	e.mu.Unlock()
}

// Permanent returns an error that ends an operation as failed with the given code (one of the
// codes of docs/API.md 11 that appear inside objects): a refusal a retry cannot change.
func Permanent(code, format string, args ...any) error { return permanent(code, format, args...) }

// RepairItem is one operation of a stored repair plan. AssetID is 0 for a file the catalog does
// not know (adopt) and for a temp file (remove_part). The places, per kind:
//
//	restore            Dst: the asset's recorded place, written again from the local copy
//	adopt              Src: the file found on the root
//	forget             Src: the asset's recorded place, checked once more before the row goes
//	remove_part        Src: the temp file
//	release_duplicate  Src: the extra copy, removed; Dst: the copy the catalog records, kept
type RepairItem struct {
	Kind    string
	AssetID int64
	Src     *Loc
	Dst     *Loc
	Size    int64
}

// repairRoot is the root a repair item works on first (blocked when it is not online).
func repairRoot(it RepairItem) string {
	if it.Kind == KindRestore || it.Kind == KindReleaseDuplicate {
		if it.Dst != nil {
			return it.Dst.Root
		}
	}
	if it.Src != nil {
		return it.Src.Root
	}
	return ""
}

// ApplyRepair turns a stored repair plan into one batch of kind repair. items is called inside
// the catalog transaction that creates the batch: it checks that the plan is still current
// (returning a *StaleError otherwise), marks what it hands over as applied, and returns the
// operations; none is ErrPlanEmpty. kinds is recorded on the batch. Operations whose root is not
// online are created blocked. The executor starts on the others at once; use RunBatch (or
// ApplyRepairJob) to follow the batch.
func (e *Engine) ApplyRepair(ctx context.Context, planID string, kinds []string, items func(tx *catalog.Tx) ([]RepairItem, error)) (Batch, error) {
	for _, k := range kinds {
		if !IsRepairKind(k) {
			return Batch{}, &KindsError{Kind: k}
		}
	}
	env := e.planEnv(true)
	var b Batch
	var ops []Op
	err := e.cat.Update(ctx, func(tx *catalog.Tx) error {
		ops = ops[:0]
		list, err := items(tx)
		if err != nil {
			return err
		}
		if len(list) == 0 {
			return ErrPlanEmpty
		}
		conn := tx.Conn()
		now := catalog.FormatTime(tx.Now())
		kj, _ := json.Marshal(kinds)
		if err := conn.Exec("INSERT INTO batches(plan_id, kind, kinds, created_at, applied_at) VALUES(?, 'repair', ?, ?, ?)",
			planID, string(kj), now, now); err != nil {
			return err
		}
		b = Batch{ID: conn.LastInsertRowID(), PlanID: planID, Kinds: kinds, CreatedAt: tx.Now().UTC().Truncate(time.Second)}
		for _, it := range list {
			steps := RepairSteps[it.Kind]
			if !IsRepairKind(it.Kind) || steps == nil {
				return &KindsError{Kind: it.Kind}
			}
			state := StateQueued
			var lastErr any
			if r := repairRoot(it); r != "" && !env.online[r] {
				state = StateBlocked
				lastErr = errorJSON(&OpError{Code: CodeRootOffline, Message: "the root this operation needs is not online"})
			}
			var asset, srcRoot, src, dstRoot, dst any
			if it.AssetID != 0 {
				asset = it.AssetID
			}
			if it.Src != nil {
				srcRoot, src = it.Src.Root, it.Src.Path
			}
			if it.Dst != nil {
				dstRoot, dst = it.Dst.Root, it.Dst.Path
			}
			if err := conn.Exec(`INSERT INTO ops(batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state, last_error, bytes, created_at, updated_at)
				VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)`, b.ID, it.Kind, asset, srcRoot, src, dstRoot, dst, steps[0], state, lastErr,
				it.Size, now, now); err != nil {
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

// ApplyRepairJob is ApplyRepair plus the storage_apply job that follows the batch, exactly as
// ApplyJob does for a sync plan (one apply job at a time: *jobs.RunningError).
func (e *Engine) ApplyRepairJob(ctx context.Context, planID string, kinds []string, items func(tx *catalog.Tx) ([]RepairItem, error)) (ApplyResult, error) {
	e.applyMu.Lock()
	defer e.applyMu.Unlock()
	if e.cfg.Jobs != nil {
		if j, ok := e.cfg.Jobs.Running(jobs.KindStorageApply); ok {
			return ApplyResult{}, &jobs.RunningError{Kind: jobs.KindStorageApply, JobID: j.ID}
		}
	}
	b, err := e.ApplyRepair(ctx, planID, kinds, items)
	if err != nil {
		return ApplyResult{}, err
	}
	return e.followBatch(b)
}

// ---- the executor's side ----------------------------------------------------------------------

// repairNeedRoot is needRoot for the repair kinds.
func repairNeedRoot(kind, step, src, dst string) string {
	switch kind {
	case KindRestore:
		if step == StepLocal || step == StepCommit {
			return ""
		}
		return dst
	case KindForget:
		if step == StepCommit {
			return ""
		}
		return src
	case KindReleaseDuplicate:
		if step == StepVerify {
			return dst
		}
		return src
	case KindAdopt:
		if step == StepCheck && dst != "" {
			return dst
		}
	}
	return src // adopt, remove_part
}

// repairCancellable is cancellable for the repair kinds: before the step that changes a root or
// the catalog for good.
func repairCancellable(kind, step string) bool {
	switch kind {
	case KindRestore:
		return step == StepLocal || step == StepCheck
	case KindForget:
		return step == StepCheck
	case KindReleaseDuplicate:
		return step != StepRelease
	case KindAdopt:
		return step == StepCheck
	}
	return true // remove_part: one step, done or not
}

// repairWanted is wanted for the repair kinds: the asset is still where the plan found it.
func (e *Engine) repairWanted(op *Op) (bool, string, error) {
	no := func(why string) (bool, string, error) { return false, why, nil }
	switch op.Kind {
	case KindRemovePart:
		live, err := e.partOwnerLive(op.srcPath())
		if err != nil || live {
			return false, "the temp file belongs to a live operation", err
		}
		return true, "", nil
	case KindAdopt:
		if op.AssetID == nil {
			return true, "", nil
		}
	}
	var a asset
	err := e.cat.View(bg, func(conn *sqlite.Conn) error {
		var err error
		a, err = loadAsset(conn, op.assetID())
		return err
	})
	if errors.Is(err, errNoAsset) {
		return no("the asset no longer exists")
	}
	if err != nil {
		return false, "", err
	}
	if a.TrashedAt != "" {
		return no("the photo is in the trash")
	}
	switch op.Kind {
	case KindRestore:
		if a.Tier != op.dstRoot() || a.StoredPath != op.dstPath() {
			return no("the asset is no longer recorded at " + op.dstRoot() + ":" + op.dstPath())
		}
	case KindForget:
		if a.Tier != op.srcRoot() || a.StoredPath != op.srcPath() {
			return no("the asset is no longer recorded at " + op.srcRoot() + ":" + op.srcPath())
		}
	case KindReleaseDuplicate:
		if a.Tier != op.dstRoot() || a.StoredPath != op.dstPath() {
			return no("the asset is no longer recorded at " + op.dstRoot() + ":" + op.dstPath())
		}
		if op.srcRoot() == a.Tier && op.srcPath() == a.StoredPath {
			return no("the copy to release is the one the catalog records")
		}
	}
	return true, "", nil
}

// partOwnerLive reports whether the temp file rel belongs to an operation that is still live
// (its Put may be running; it removes the file itself when it replays).
func (e *Engine) partOwnerLive(rel string) (bool, error) {
	_, owner, byOp, ok := fsx.ParsePartName(rel)
	if !ok || !byOp {
		return false, nil
	}
	var live bool
	err := e.cat.View(bg, func(conn *sqlite.Conn) error {
		st, err := conn.QueryText("SELECT state FROM ops WHERE id = ?", owner)
		if err == sqlite.ErrNoRows {
			return nil
		}
		live = err == nil && isLive(st)
		return err
	})
	return live, err
}

// stepRepair runs one step of a repair operation.
func (e *Engine) stepRepair(op *Op) error {
	switch op.Kind {
	case KindRemovePart:
		return e.stepRemovePart(op)
	case KindAdopt:
		return e.stepAdopt(op)
	}
	var a asset
	err := e.cat.View(bg, func(conn *sqlite.Conn) error {
		var err error
		a, err = loadAsset(conn, op.assetID())
		return err
	})
	if errors.Is(err, errNoAsset) {
		return permanent(CodeSourceGone, "the asset of this operation no longer exists")
	}
	if err != nil {
		return err
	}
	switch op.Kind {
	case KindRestore:
		return e.stepRestore(op, &a)
	case KindForget:
		return e.stepForget(op, &a)
	case KindReleaseDuplicate:
		return e.stepReleaseDuplicate(op, &a)
	}
	return permanent(CodeInternal, "no executor for kind %q", op.Kind)
}

// done ends an operation in state done after its last step, with extra in the same transaction.
func (e *Engine) done(op *Op, extra func(tx *catalog.Tx, n *Op) error) error {
	return e.advance(op, op.Step, func(n *Op) { n.State = StateDone }, extra)
}

// skip ends an operation as skipped: the repair is no longer needed.
func (e *Engine) skip(op *Op, why string, extra func(tx *catalog.Tx, n *Op) error) error {
	return e.advance(op, op.Step, func(n *Op) {
		n.State = StateSkipped
		n.LastError = &OpError{Code: CodeCancelled, Message: why}
	}, extra)
}

func (e *Engine) stepRemovePart(op *Op) error {
	root, err := e.root(op.srcRoot())
	if err != nil {
		return err
	}
	rel := op.srcPath()
	if !fsx.IsPartName(rel) {
		return permanent(CodeInternal, "%s:%s is not a temp file; remove_part removes only those", op.srcRoot(), rel)
	}
	if live, err := e.partOwnerLive(rel); err != nil {
		return err
	} else if live {
		return e.skip(op, "the temp file belongs to a live operation", nil)
	}
	if err := root.Remove(rel); err != nil {
		return err
	}
	return e.done(op, nil)
}

func (e *Engine) stepAdopt(op *Op) error {
	if op.Step == StepCheck {
		// A known asset (misplaced): its recorded copy must still be missing. If it is back
		// (a root that was remounted), the file found is a second copy for the next verify,
		// and nothing is re-pointed.
		if op.AssetID == nil || op.Dst == nil {
			return e.advance(op, StepAdopt, nil, nil)
		}
		var a asset
		err := e.cat.View(bg, func(conn *sqlite.Conn) error {
			var err error
			a, err = loadAsset(conn, op.assetID())
			return err
		})
		if errors.Is(err, errNoAsset) {
			return e.skip(op, "the asset no longer exists", nil)
		}
		if err != nil {
			return err
		}
		if a.Tier != op.dstRoot() || a.StoredPath != op.dstPath() {
			return e.skip(op, "the asset is no longer recorded at "+op.dstRoot()+":"+op.dstPath(), nil)
		}
		root, err := e.root(op.dstRoot())
		if err != nil {
			return err
		}
		size, _, err := root.Stat(op.dstPath())
		switch {
		case err == nil && size == a.Size:
			return e.skip(op, "the recorded copy at "+op.dstRoot()+":"+op.dstPath()+" is there again", nil)
		case err == nil, errors.Is(err, fsx.ErrNotExist):
			return e.advance(op, StepAdopt, nil, nil)
		}
		return err
	}
	e.mu.Lock()
	fn := e.adopter
	e.mu.Unlock()
	if fn == nil {
		// The daemon installs it when it opens the library (internal/reconcile); an adopt that
		// the recovery resumed before that waits with backoff instead of failing.
		return retryable(CodeInternal, "waiting for the adopter (internal/reconcile) to be installed")
	}
	if _, err := e.root(op.srcRoot()); err != nil {
		return err
	}
	id, err := fn(e.ctx, op.srcRoot(), op.srcPath(), op.assetID())
	if err != nil {
		return err
	}
	return e.advance(op, op.Step, func(n *Op) {
		n.State = StateDone
		if id != 0 {
			n.AssetID = &id
		}
	}, func(tx *catalog.Tx, _ *Op) error {
		if id == 0 || op.AssetID != nil {
			return nil
		}
		return tx.Conn().Exec("UPDATE ops SET asset_id = ? WHERE id = ? AND asset_id IS NULL", id, op.ID)
	})
}

// restoreLocal finds an intact local copy of the asset and pins it: the cache's copy of the
// original, checked against the asset's hash, or else the inbox copy. It returns the path.
func (e *Engine) restoreLocal(op *Op, a *asset, check bool) (string, error) {
	key := originalKey(a)
	e.mu.Lock()
	h := e.pins[op.ID]
	e.mu.Unlock()
	if h == nil {
		if nh, err := e.cache.Pin(cache.Originals, key); err == nil {
			h = nh
			e.mu.Lock()
			old := e.pins[op.ID]
			e.pins[op.ID] = nh
			e.mu.Unlock()
			if old != nil {
				old.Release()
			}
		}
	}
	if h != nil {
		if !check {
			return h.Path(), nil
		}
		sum, err := hashFile(e.ctx, h.Path())
		if err == nil && sum == a.SHA {
			return h.Path(), nil
		}
		if err != nil && !errors.Is(err, os.ErrNotExist) {
			return "", err
		}
		// The cached copy is not intact: never use it, and drop it.
		e.releasePin(op.ID)
		if rerr := e.cache.Remove(cache.Originals, key); rerr != nil && !errors.Is(rerr, cache.ErrPinned) {
			return "", rerr
		}
	}
	if a.ImportID != "" {
		p := filepath.Join(e.inbox, filepath.FromSlash(e.findInbox(a)))
		if _, err := os.Stat(p); err == nil {
			if !check {
				return p, nil
			}
			sum, err := hashFile(e.ctx, p)
			if err != nil {
				return "", err
			}
			if sum == a.SHA {
				return p, nil
			}
		}
	}
	return "", permanent(CodeSourceGone, "asset %d has no intact copy on this machine (cache or inbox) to restore from; forget is the remaining repair", a.ID)
}

func (e *Engine) stepRestore(op *Op, a *asset) error {
	root, err := e.root(op.dstRoot())
	if err != nil {
		return err
	}
	dst := op.dstPath()
	switch op.Step {
	case StepLocal:
		if _, err := e.restoreLocal(op, a, true); err != nil {
			return err
		}
		return e.advance(op, StepCheck, nil, nil)

	case StepCheck:
		// Look at the recorded copy once more. Intact again (a root that was remounted): nothing
		// to do. Missing: write it. Different: move it aside into the root's trash (it is never
		// deleted here), then write it.
		err := verifyCopy(e.ctx, root, dst, fsx.VerifyHash, a)
		switch {
		case err == nil:
			return e.skip(op, "the copy at "+op.dstRoot()+":"+dst+" is intact", func(tx *catalog.Tx, _ *Op) error {
				return tx.Conn().Exec("UPDATE assets SET stored_verified_at = ? WHERE id = ? AND tier = ? AND stored_path = ?",
					catalog.FormatTime(tx.Now()), a.ID, op.dstRoot(), dst)
			})
		case errors.Is(err, fsx.ErrNotExist):
		case errors.Is(err, fsx.ErrMismatch):
			if err := e.quarantine(root, dst, op); err != nil {
				return err
			}
		default:
			return err
		}
		return e.advance(op, StepPut, func(n *Op) { n.detail.Wrote = false }, nil)

	case StepPut:
		if err := mkdirParent(root, dst); err != nil {
			return err
		}
		return e.putOriginal(op, root, dst, a, func() (*os.File, error) {
			p, err := e.restoreLocal(op, a, false)
			if err != nil {
				return nil, &opErr{class: fsx.ClassRetryable, code: CodeSourceGone, back: StepLocal,
					msg: fmt.Sprintf("the local copy went away: %v", err)}
			}
			return os.Open(p)
		})

	case StepVerify:
		return e.verifyOriginal(op, root, dst, a, func() (string, error) {
			e.releasePin(op.ID)
			return StepLocal, nil
		})

	case StepCommit:
		// The commit point: the copy at the recorded place is verified again.
		err := e.done(op, func(tx *catalog.Tx, _ *Op) error {
			return tx.Conn().Exec("UPDATE assets SET stored_verified_at = ? WHERE id = ? AND tier = ? AND stored_path = ?",
				catalog.FormatTime(tx.Now()), a.ID, op.dstRoot(), dst)
		})
		if err == nil {
			e.releasePin(op.ID)
			e.assetsEvent(events.ReasonStorage, a)
		}
		return err
	}
	return permanent(CodeInternal, "restore has no step %q", op.Step)
}

func (e *Engine) stepForget(op *Op, a *asset) error {
	switch op.Step {
	case StepCheck:
		root, err := e.root(op.srcRoot())
		if err != nil {
			return err
		}
		err = verifyCopy(e.ctx, root, op.srcPath(), fsx.VerifyHash, a)
		switch {
		case err == nil:
			return e.skip(op, "the copy at "+op.srcRoot()+":"+op.srcPath()+" is intact", func(tx *catalog.Tx, _ *Op) error {
				return tx.Conn().Exec("UPDATE assets SET stored_verified_at = ? WHERE id = ? AND tier = ? AND stored_path = ?",
					catalog.FormatTime(tx.Now()), a.ID, op.srcRoot(), op.srcPath())
			})
		case errors.Is(err, fsx.ErrNotExist), errors.Is(err, fsx.ErrMismatch):
			return e.advance(op, StepCommit, nil, nil)
		}
		return err

	case StepCommit:
		// The commit point: the asset leaves the catalog. A bad copy on the root stays where it
		// is; its keywords, collection memberships and edit history go with the row.
		err := e.done(op, func(tx *catalog.Tx, _ *Op) error {
			cur, err := loadAsset(tx.Conn(), a.ID)
			if errors.Is(err, errNoAsset) {
				return nil
			}
			if err != nil {
				return err
			}
			if cur.Tier != op.srcRoot() || cur.StoredPath != op.srcPath() {
				return permanent(CodeInternal, "the asset moved to %s:%s since the check; it is not forgotten", cur.Tier, cur.StoredPath)
			}
			return deleteAsset(tx, a.ID)
		})
		if err == nil {
			e.assetsEvent(events.ReasonStorage, a)
			e.pub.Publish(events.Folders(events.FoldersCounts))
		}
		return err
	}
	return permanent(CodeInternal, "forget has no step %q", op.Step)
}

// deleteAsset removes an asset row inside a catalog transaction: the rows that hang on it go by
// the schema's cascades, and a stack it belonged to keeps a top (or is dissolved when one member
// is left). Files are not touched.
func deleteAsset(tx *catalog.Tx, id int64) error {
	conn := tx.Conn()
	var stack int64
	if err := conn.QueryRow("SELECT ifnull(stack_id, 0) FROM assets WHERE id = ?", id).Scan(&stack); err != nil {
		if err == sqlite.ErrNoRows {
			return nil
		}
		return err
	}
	if err := conn.Exec("DELETE FROM assets WHERE id = ?", id); err != nil {
		return err
	}
	if stack == 0 {
		return nil
	}
	n, err := conn.QueryInt64("SELECT count(*) FROM assets WHERE stack_id = ?", stack)
	if err != nil {
		return err
	}
	switch {
	case n == 1:
		return conn.Exec("UPDATE assets SET stack_id = NULL, stack_top = 1 WHERE stack_id = ?", stack)
	case n > 1:
		tops, err := conn.QueryInt64("SELECT count(*) FROM assets WHERE stack_id = ? AND stack_top = 1", stack)
		if err != nil || tops > 0 {
			return err
		}
		return conn.Exec("UPDATE assets SET stack_top = 1 WHERE id = (SELECT min(id) FROM assets WHERE stack_id = ?)", stack)
	}
	return nil
}

func (e *Engine) stepReleaseDuplicate(op *Op, a *asset) error {
	switch op.Step {
	case StepVerify:
		// The copy the catalog records must be intact before anything else goes.
		root, err := e.root(op.dstRoot())
		if err != nil {
			return err
		}
		err = verifyCopy(e.ctx, root, op.dstPath(), fsx.VerifyHash, a)
		switch {
		case err == nil:
			return e.advance(op, StepCheck, nil, func(tx *catalog.Tx, _ *Op) error {
				return tx.Conn().Exec("UPDATE assets SET stored_verified_at = ? WHERE id = ? AND tier = ? AND stored_path = ?",
					catalog.FormatTime(tx.Now()), a.ID, op.dstRoot(), op.dstPath())
			})
		case errors.Is(err, fsx.ErrNotExist), errors.Is(err, fsx.ErrMismatch):
			return permanent(CodeHashMismatch, "the copy the catalog records at %s:%s does not verify (%v); the other copy at %s:%s is kept",
				op.dstRoot(), op.dstPath(), err, op.srcRoot(), op.srcPath())
		}
		return err

	case StepCheck:
		// The extra copy goes only if it really is a copy of this asset.
		root, err := e.root(op.srcRoot())
		if err != nil {
			return err
		}
		err = verifyCopy(e.ctx, root, op.srcPath(), fsx.VerifyHash, a)
		switch {
		case err == nil, errors.Is(err, fsx.ErrNotExist):
			return e.advance(op, StepRelease, nil, nil)
		case errors.Is(err, fsx.ErrMismatch):
			return permanent(CodeDestExists, "%s:%s is not a copy of asset %d (%v); it is not removed", op.srcRoot(), op.srcPath(), a.ID, err)
		}
		return err

	case StepRelease:
		// I2 for repairs: the catalog records the kept copy (durable), it was verified, and the
		// extra copy hashed to the asset.
		if a.Tier != op.dstRoot() || a.StoredPath != op.dstPath() {
			return permanent(CodeInternal, "refusing to release %s:%s: the catalog records the asset at %s:%s", op.srcRoot(), op.srcPath(), a.Tier, a.StoredPath)
		}
		root, err := e.root(op.srcRoot())
		if err != nil {
			return err
		}
		if err := root.Remove(op.srcPath()); err != nil {
			return err
		}
		if err := root.Remove(SidecarName(op.srcPath())); err != nil {
			return err
		}
		return e.done(op, nil)
	}
	return permanent(CodeInternal, "release_duplicate has no step %q", op.Step)
}

// ErrorCode is the code of docs/API.md 11 the operation error carries (the job and per-item
// error lists use it).
func (e *opErr) ErrorCode() string { return e.code }
