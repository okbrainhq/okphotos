package storage

import (
	"context"
	"errors"
	"fmt"
	"sort"
	"syscall"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// This file is the executor's frame: the index of live operations, the dispatcher, the worker
// loop that runs one operation step by step, and what happens to an operation on an error. The
// steps themselves are in steps.go.

// bg is the context of the executor's short catalog transactions. They are not cancelled by a
// shutdown: recording a step that has happened is always better than replaying it.
var bg = context.Background()

// liveOp is what the dispatcher needs to know about a live operation.
type liveOp struct {
	id, batch, asset int64
	kind, state      string
	step             string
	src, dst         string // roots
}

// liveIndex holds every live operation (queued, running, retrying, blocked). The catalog is
// the truth; the index is rebuilt from it at Start and follows every write the engine makes.
type liveIndex struct {
	ops   map[int64]*liveOp
	order []int64 // ids ascending; may hold ids that are no longer in ops
}

func (x *liveIndex) put(op *Op) {
	if !isLive(op.State) {
		delete(x.ops, op.ID)
		return
	}
	l, ok := x.ops[op.ID]
	if !ok {
		l = &liveOp{id: op.ID}
		x.ops[op.ID] = l
		if n := len(x.order); n > 0 && x.order[n-1] > op.ID {
			x.order = append(x.order, op.ID)
			sort.Slice(x.order, func(i, j int) bool { return x.order[i] < x.order[j] })
		} else if n == 0 || x.order[n-1] != op.ID {
			x.order = append(x.order, op.ID)
		}
	}
	l.batch, l.asset, l.kind, l.state, l.step = op.batchID(), op.assetID(), op.Kind, op.State, op.Step
	l.src, l.dst = op.srcRoot(), op.dstRoot()
}

// each calls fn for every live operation in id order, compacting the order slice on the way.
func (x *liveIndex) each(fn func(l *liveOp)) {
	keep := x.order[:0]
	var last int64 = -1
	for _, id := range x.order {
		l, ok := x.ops[id]
		if !ok || id == last {
			continue
		}
		last = id
		keep = append(keep, id)
		fn(l)
	}
	x.order = keep
}

// needRoot is the root a step works on, or "" for a step that touches only the catalog and the
// local disk. An operation is blocked while that root is not online.
func needRoot(kind, step, src, dst string) string {
	if IsRepairKind(kind) {
		return repairNeedRoot(kind, step, src, dst)
	}
	switch kind {
	case KindStore:
		if step == StepCommit {
			return ""
		}
		return RootWorking
	case KindPromote, KindDemote:
		switch step {
		case StepLocal, StepRelease:
			return src
		case StepCommit, StepDone:
			return ""
		}
		return dst
	case KindSidecarPut:
		if step == StepBuild || step == StepCommit {
			return ""
		}
		return dst
	}
	if step == StepCommit {
		return ""
	}
	return dst
}

// beforeAnyWrite reports whether an operation at this step has, at most, made directories and
// fetched a local copy. While that is so, an operation that is no longer wanted can simply end
// as skipped. (A put that a killed run completed without recording it leaves an uncommitted
// copy behind in that case, exactly like a cancelled operation; the next promote adopts it.)
func beforeAnyWrite(kind, step string) bool {
	switch kind {
	case KindStore:
		return step == StepMkdir || step == StepPut
	case KindPromote, KindDemote:
		return step == StepLocal || step == StepMkdir || step == StepPut
	}
	return step == kindSteps(kind)[0]
}

// cancellable reports whether a waiting operation may still be cancelled with its batch: it has
// done nothing that the catalog would have to follow. A promote or demote before its commit
// point leaves at most an uncommitted copy on the destination; a sidecar write before its
// commit leaves the plan asking for it again; a move or trash is cancellable only before its
// rename.
func cancellable(kind, step string) bool {
	if IsRepairKind(kind) {
		return repairCancellable(kind, step)
	}
	switch kind {
	case KindPromote, KindDemote:
		return !isPhase2(kind, step) && step != StepSidecar
	case KindSidecarPut:
		return step != StepCommit
	case KindMove, KindTrash:
		return step == StepMkdir
	}
	return false
}

// ---- catalog writes of the executor ---------------------------------------------------------

// save writes every mutable column of op in one transaction, after extra (which records the
// result of the step and may still change n). On success the live index, the events and the
// waiters follow. On failure nothing changed, in the catalog or in *op.
func (e *Engine) save(op *Op, n Op, extra func(tx *catalog.Tx, n *Op) error) error {
	err := e.cat.Update(bg, func(tx *catalog.Tx) error {
		if extra != nil {
			if err := extra(tx, &n); err != nil {
				return err
			}
		}
		n.UpdatedAt = tx.Now().UTC().Truncate(time.Second)
		var next any
		if n.NextTryAt != nil {
			next = catalog.FormatTime(*n.NextTryAt)
		}
		var srcRoot, src, dstRoot, dst any
		if n.Src != nil {
			srcRoot, src = n.Src.Root, n.Src.Path
		}
		if n.Dst != nil {
			dstRoot, dst = n.Dst.Root, n.Dst.Path
		}
		return tx.Conn().Exec(`UPDATE ops SET src_root = ?, src = ?, dst_root = ?, dst = ?, step = ?, state = ?,
			attempts = ?, next_try_at = ?, last_error = ?, bytes = ?, meta_rev = ?, detail = ?, updated_at = ? WHERE id = ?`,
			srcRoot, src, dstRoot, dst, n.Step, n.State, n.Attempts, next, errorJSON(n.LastError), n.Bytes, n.metaRev,
			detailJSON(n.detail), catalog.FormatTime(n.UpdatedAt), n.ID)
	})
	if err != nil {
		return err
	}
	*op = n
	e.mu.Lock()
	e.index.put(op)
	e.mu.Unlock()
	e.pub.Publish(events.Op(*op))
	e.notify()
	return nil
}

// advance records that the current step is done: the next step, plus what mut changes on the
// row and what extra writes to the catalog, all in one transaction.
func (e *Engine) advance(op *Op, next string, mut func(n *Op), extra func(tx *catalog.Tx, n *Op) error) error {
	n := *op
	n.Step = next
	n.LastError = nil
	n.NextTryAt = nil
	if mut != nil {
		mut(&n)
	}
	return e.save(op, n, extra)
}

// ---- errors ---------------------------------------------------------------------------------

// opErr is an error with its class and code already decided by the step that met it.
type opErr struct {
	class fsx.Class
	code  string
	msg   string
	// back, for a retryable error, is the step to run again (an earlier one than the step that
	// failed); mut adjusts the row for it.
	back string
	mut  func(n *Op)
}

func (e *opErr) Error() string { return e.code + ": " + e.msg }

func permanent(code, format string, args ...any) error {
	return &opErr{class: fsx.ClassPermanent, code: code, msg: fmt.Sprintf(format, args...)}
}

func retryable(code, format string, args ...any) error {
	return &opErr{class: fsx.ClassRetryable, code: code, msg: fmt.Sprintf(format, args...)}
}

// classify turns any error of a step into a class and the last_error object.
func classify(err error) (fsx.Class, *OpError) {
	var oe *opErr
	if errors.As(err, &oe) {
		return oe.class, &OpError{Code: oe.code, Message: oe.msg}
	}
	msg := err.Error()
	var fe *fsx.Error
	if !errors.As(err, &fe) {
		// Not from a root: the local disk or the catalog. Usually a full or busy disk.
		code := CodeIO
		switch {
		case errors.Is(err, cache.ErrHashMismatch):
			return fsx.ClassPermanent, &OpError{Code: CodeHashMismatch, Message: msg}
		case errors.Is(err, syscall.ENOSPC):
			code = CodeNoSpace
		}
		return fsx.ClassRetryable, &OpError{Code: code, Message: msg}
	}
	class := fsx.Classify(err)
	code := CodeIO
	switch {
	case errors.Is(err, fsx.ErrStalled):
		code = CodeTimeout
	case errors.Is(err, fsx.ErrOffline):
		code = CodeRootOffline
	case errors.Is(err, fsx.ErrRenameFailed), errors.Is(err, syscall.EXDEV):
		code = CodeRenameFailed
	case errors.Is(err, fsx.ErrExists):
		code = CodeDestExists
	case errors.Is(err, fsx.ErrNotExist):
		code = CodeSourceGone
	case errors.Is(err, fsx.ErrMismatch):
		code = CodeHashMismatch
	case errors.Is(err, syscall.ENOSPC):
		code = CodeNoSpace
	case errors.Is(err, syscall.ETIMEDOUT):
		code = CodeTimeout
	}
	return class, &OpError{Code: code, Message: msg}
}

// ---- dispatcher -----------------------------------------------------------------------------

// loop is the dispatcher: it starts runnable operations while workers are free, and sleeps
// until an operation changes, a root changes or a retry is due.
func (e *Engine) loop() {
	defer e.wg.Done()
	for {
		next := e.dispatch()
		var timer <-chan time.Time
		if !next.IsZero() {
			d := next.Sub(e.clock.Now())
			if d < time.Millisecond {
				d = time.Millisecond
			}
			timer = e.clock.After(d)
		}
		select {
		case <-e.ctx.Done():
			return
		case <-e.wake:
		case <-timer:
		}
	}
}

// pass is the result of one look at the live index.
type pass struct {
	run       []int64 // runnable now, stores first, each in id order
	block     []int64 // queued, but the root they need is not online
	unblock   []int64 // blocked, and the root is back
	nextRetry time.Time
}

// scan decides, under e.mu, what every live operation can do now. An operation runs when no
// worker holds it, it is the oldest live operation of its asset (a sidecar write waits for the
// move before it), its retry time has come, the release phase of its batch is open, and the
// root its next step needs is online.
func (e *Engine) scanLocked(now time.Time) pass { return e.candidatesLocked(now, len(e.index.ops)) }

func (e *Engine) candidatesLocked(now time.Time, limit int) pass {
	var p pass
	// The release phase of a batch opens when none of its promotes and demotes is still
	// copying (STORAGE.md 8.2).
	copying := map[int64]bool{}
	e.index.each(func(l *liveOp) {
		if l.batch != 0 && isTier(l.kind) && !isPhase2(l.kind, l.step) {
			copying[l.batch] = true
		}
	})
	seen := map[int64]bool{}
	var stores, others []int64
	e.index.each(func(l *liveOp) {
		first := true
		if l.asset != 0 {
			first = !seen[l.asset]
			seen[l.asset] = true
		}
		if e.active[l.id] || !first {
			return
		}
		if l.state == StateRetrying {
			if at := e.retryAt[l.id]; at.After(now) {
				if p.nextRetry.IsZero() || at.Before(p.nextRetry) {
					p.nextRetry = at
				}
				return
			}
		}
		if isPhase2(l.kind, l.step) && copying[l.batch] {
			return
		}
		if role := needRoot(l.kind, l.step, l.src, l.dst); role != "" && !e.rootOnline(role) {
			if l.state != StateBlocked {
				p.block = append(p.block, l.id)
			}
			return
		}
		// Only the first candidates can launch. Still visit the rest to
		// preserve per-asset ordering, blocking and retry bookkeeping.
		if l.kind == KindStore {
			if len(stores) < limit {
				stores = append(stores, l.id)
			}
		} else if len(others) < limit {
			others = append(others, l.id)
		}
		if l.state == StateBlocked {
			p.unblock = append(p.unblock, l.id)
		}
	})
	p.run = append(stores, others...)
	return p
}

// dispatch starts runnable operations while worker slots are free and keeps the `blocked`
// state of waiting operations in step with the roots. It returns when the next retry is due.
func (e *Engine) dispatch() time.Time {
	if e.ctx.Err() != nil {
		return time.Time{}
	}
	e.syncNew()
	e.mu.Lock()
	p := e.candidatesLocked(e.clock.Now(), cap(e.slots))
	started := map[int64]bool{}
launch:
	for _, id := range p.run {
		select {
		case e.slots <- struct{}{}:
		default:
			break launch // the next pass comes when a worker returns
		}
		e.active[id] = true
		started[id] = true
		e.wg.Add(1)
		go e.work(id)
	}
	// Claim the operations whose state is about to be rewritten, so nothing else touches them.
	var block, unblock []int64
	for _, id := range p.block {
		e.active[id] = true
		block = append(block, id)
	}
	for _, id := range p.unblock {
		if !started[id] {
			e.active[id] = true
			unblock = append(unblock, id)
		}
	}
	e.mu.Unlock()
	if len(block) > 0 {
		e.bulkState(block, StateBlocked, &OpError{Code: CodeRootOffline, Message: "the root this operation needs is not online"})
	}
	if len(unblock) > 0 {
		e.bulkState(unblock, StateQueued, nil)
	}
	return p.nextRetry
}

// bulkState moves claimed, waiting operations to another waiting state and releases the claim.
func (e *Engine) bulkState(ids []int64, state string, lastErr *OpError) {
	var ops []Op
	err := e.cat.Update(bg, func(tx *catalog.Tx) error {
		ops = ops[:0]
		now := catalog.FormatTime(tx.Now())
		for _, id := range ids {
			if err := tx.Conn().Exec("UPDATE ops SET state = ?, last_error = ?, next_try_at = NULL, updated_at = ? WHERE id = ? AND state IN "+liveStatesSQL,
				state, errorJSON(lastErr), now, id); err != nil {
				return err
			}
			op, err := loadOp(tx.Conn(), id)
			if err != nil {
				return err
			}
			ops = append(ops, op)
		}
		return nil
	})
	e.mu.Lock()
	for _, id := range ids {
		delete(e.active, id)
		delete(e.retryAt, id)
	}
	if err == nil {
		for i := range ops {
			e.index.put(&ops[i])
		}
	}
	e.mu.Unlock()
	if err != nil {
		e.logf("storage: marking %d operations %s: %v", len(ids), state, err)
		return
	}
	for i := range ops {
		e.pub.Publish(events.Op(ops[i]))
	}
	e.notify()
}

// ---- worker ---------------------------------------------------------------------------------

func (e *Engine) work(id int64) {
	defer e.wg.Done()
	defer func() {
		<-e.slots
		e.mu.Lock()
		delete(e.active, id)
		e.mu.Unlock()
		e.kick()
		e.notify()
	}()
	e.runOp(id)
}

func (e *Engine) hook(op *Op, step, when string) {
	if e.cfg.StepHook != nil {
		e.cfg.StepHook(StepEvent{Op: *op, Step: step, When: when})
	}
}

// runOp runs one operation from ops.step until it ends, has to wait (a retry, an offline root,
// the release phase of its batch) or the engine stops. Every step first checks whether its
// effect already exists, so starting again at ops.step after a crash converges (STORAGE.md 8,
// the replay rule).
func (e *Engine) runOp(id int64) {
	var op Op
	err := e.cat.View(bg, func(conn *sqlite.Conn) error {
		var err error
		op, err = loadOp(conn, id)
		return err
	})
	if err != nil || !isLive(op.State) {
		e.mu.Lock()
		delete(e.index.ops, id)
		e.mu.Unlock()
		return
	}
	n := op
	n.State, n.NextTryAt = StateRunning, nil
	n.Attempts++
	if err := e.save(&op, n, nil); err != nil {
		e.logf("storage: %s: %v", &op, err)
		e.retryLater(&op)
		return
	}
	for {
		if e.ctx.Err() != nil {
			e.park(&op)
			return
		}
		if beforeAnyWrite(op.Kind, op.Step) {
			// Before an operation starts it checks that the desired state still asks for it
			// (STORAGE.md 7.4). "Starts" is taken as: before it has written anything that the
			// catalog would have to follow.
			ok, why, err := e.wanted(&op)
			if err != nil {
				e.fail(&op, err)
				return
			}
			if !ok {
				e.finish(&op, StateSkipped, &OpError{Code: CodeCancelled, Message: why})
				return
			}
		}
		if isPhase2(op.Kind, op.Step) && !e.releaseOpen(op.batchID()) {
			// The copy is done. The release waits until every copy of the batch is.
			e.releasePin(op.ID)
			n := op
			n.State = StateQueued
			if err := e.save(&op, n, nil); err != nil {
				e.logf("storage: %s: %v", &op, err)
			}
			return
		}
		step := op.Step
		e.hook(&op, step, "before")
		err := e.step(&op)
		if err != nil {
			e.fail(&op, err)
			return
		}
		e.mu.Lock()
		delete(e.fails, op.ID)
		e.mu.Unlock()
		e.hook(&op, step, "after")
		if !isLive(op.State) {
			e.ended(&op)
			return
		}
	}
}

// releaseOpen reports whether no promote or demote of the batch is still in its copy phase.
func (e *Engine) releaseOpen(batch int64) bool {
	if batch == 0 {
		return true
	}
	e.mu.Lock()
	defer e.mu.Unlock()
	open := true
	e.index.each(func(l *liveOp) {
		if l.batch == batch && isTier(l.kind) && !isPhase2(l.kind, l.step) {
			open = false
		}
	})
	return open
}

// park puts an operation that was interrupted by a shutdown back in the queue, at its step.
func (e *Engine) park(op *Op) {
	n := *op
	n.State = StateQueued
	if err := e.save(op, n, nil); err != nil {
		e.logf("storage: %s: %v", op, err)
	}
}

// retryLater is the fallback when the catalog itself refuses a write: the operation stays as
// it is in the catalog and is looked at again after a backoff.
func (e *Engine) retryLater(op *Op) {
	e.mu.Lock()
	e.fails[op.ID]++
	if l, ok := e.index.ops[op.ID]; ok {
		l.state = StateRetrying
	}
	e.retryAt[op.ID] = e.clock.Now().Add(e.cfg.Backoff(e.fails[op.ID]))
	e.mu.Unlock()
}

// fail decides what an error means for the operation (STORAGE.md 5.1): an offline or stalled
// root parks it as blocked, a retryable error schedules a retry with backoff, a permanent error
// ends it as failed. Nothing is ever worked around.
func (e *Engine) fail(op *Op, err error) {
	if e.ctx.Err() != nil && errors.Is(err, context.Canceled) {
		e.park(op)
		return
	}
	class, oerr := classify(err)
	n := *op
	n.LastError = oerr
	var oe *opErr
	if errors.As(err, &oe) && class == fsx.ClassRetryable {
		if oe.back != "" {
			n.Step = oe.back
		}
		if oe.mut != nil {
			oe.mut(&n)
		}
	}
	e.mu.Lock()
	batchCancelled := op.BatchID != nil && e.cancelled[*op.BatchID]
	e.mu.Unlock()
	if class != fsx.ClassPermanent && batchCancelled && cancellable(n.Kind, n.Step) {
		// The batch was cancelled while this operation was in flight; it would only wait now.
		e.finish(op, StateCancelled, &OpError{Code: CodeCancelled, Message: "the batch was cancelled"})
		return
	}
	switch class {
	case fsx.ClassOffline:
		n.State = StateBlocked
	case fsx.ClassRetryable:
		e.mu.Lock()
		e.fails[op.ID]++
		at := e.clock.Now().Add(e.cfg.Backoff(e.fails[op.ID]))
		e.retryAt[op.ID] = at
		e.mu.Unlock()
		at = at.UTC()
		n.State, n.NextTryAt = StateRetrying, &at
	default:
		n.State = StateFailed
	}
	if serr := e.save(op, n, nil); serr != nil {
		e.logf("storage: %s: %v (after %v)", op, serr, err)
		e.retryLater(op)
		return
	}
	if n.State == StateFailed {
		e.logf("storage: %s failed: %s", op, oerr.Message)
		e.ended(op)
	}
}

// finish ends an operation in a terminal state.
func (e *Engine) finish(op *Op, state string, lastErr *OpError) {
	n := *op
	n.State, n.LastError, n.NextTryAt = state, lastErr, nil
	if err := e.save(op, n, nil); err != nil {
		e.logf("storage: %s: %v", op, err)
		e.retryLater(op)
		return
	}
	e.ended(op)
}

// ended cleans up after an operation reached a terminal state.
func (e *Engine) ended(op *Op) {
	e.releasePin(op.ID)
	e.mu.Lock()
	delete(e.fails, op.ID)
	delete(e.retryAt, op.ID)
	e.mu.Unlock()
	if op.BatchID != nil {
		e.settleBatch(*op.BatchID)
	}
}

func (e *Engine) releasePin(id int64) {
	e.mu.Lock()
	h := e.pins[id]
	delete(e.pins, id)
	e.mu.Unlock()
	if h != nil {
		h.Release()
	}
}

// wanted reports whether the desired state still asks for the operation, exactly as it was
// planned. It is asked only before the first step, when nothing has been done yet.
func (e *Engine) wanted(op *Op) (bool, string, error) {
	if IsRepairKind(op.Kind) {
		return e.repairWanted(op)
	}
	var a asset
	err := e.cat.View(bg, func(conn *sqlite.Conn) error {
		var err error
		a, err = loadAsset(conn, op.assetID())
		return err
	})
	if errors.Is(err, errNoAsset) {
		return false, "the asset no longer exists", nil
	}
	if err != nil {
		return false, "", err
	}
	no := func(why string) (bool, string, error) { return false, why, nil }
	switch op.Kind {
	case KindStore:
		if a.Tier != "" {
			return no("the asset is already stored")
		}
	case KindPromote, KindDemote:
		if a.planKind() != op.Kind || a.Tier != op.srcRoot() || a.StoredPath != op.srcPath() || a.WantPath != op.dstPath() {
			return no("the desired state no longer asks for this " + op.Kind)
		}
	case KindMove:
		if a.planKind() != KindMove || a.Tier != op.dstRoot() || a.StoredPath != op.srcPath() || a.WantPath != op.dstPath() {
			return no("the desired state no longer asks for this move")
		}
	case KindTrash:
		if a.planKind() != KindTrash || a.StoredPath != op.srcPath() {
			return no("the photo is no longer in the trash")
		}
	case KindSidecarPut:
		if a.Tier == "" || a.TrashedAt != "" || a.Tier != a.WantTier || a.MetaRev == a.SidecarRevStored {
			return no("the sidecar is no longer out of date")
		}
	}
	return true, "", nil
}
