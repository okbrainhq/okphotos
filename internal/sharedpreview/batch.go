package sharedpreview

import (
	"context"
	"errors"
	"io/fs"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
)

// ErrInterrupted is returned when a FetchBatch ends before delivering an item.
var ErrInterrupted = errors.New("sharedpreview: batch fetch interrupted")

type fetchKey struct {
	kind cache.Kind
	sha  string
	rev  int64
}

type fetchOutcome int

const (
	outcomeNone fetchOutcome = iota
	outcomeHit
	outcomeMiss
	outcomeErr
	outcomeUnset
)

type itemState int

const (
	statePending itemState = iota
	stateRunning
	stateDone
	stateDropped
)

type fetchItem struct {
	key        fetchKey
	assetSHA   [32]byte
	rel        string
	enqueuedAt time.Time

	state         itemState
	batch         *activeBatch
	renderWaiters int
	totalWaiters  int
	delivered     bool
	done          chan struct{}
	outcome       fetchOutcome
	err           error
	hold          *cache.Handle
	holdRefs      int
}

type activeBatch struct {
	kind         cache.Kind
	items        []*fetchItem
	ctx          context.Context
	cancel       context.CancelFunc
	canceled     bool
	finalOutcome fetchOutcome
	finalErr     error
}

// isGenuineMissErr reports whether a per-item FetchBatch error proves the shared object
// is absent or corrupt (safe to fall back to the original), as opposed to offline,
// stalled, canceled, or transport errors.
func isGenuineMissErr(err error) bool {
	if err == nil {
		return false
	}
	if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
		return false
	}
	if fsx.Classify(err) == fsx.ClassOffline {
		return false
	}
	return errors.Is(err, fsx.ErrNotExist) || errors.Is(err, fs.ErrNotExist) || errors.Is(err, fsx.ErrMismatch)
}

func (e *Engine) maxBatchSize(kind cache.Kind) int {
	if kind == cache.Previews {
		return e.cfg.PreviewBatchSize
	}
	return e.cfg.ThumbBatchSize
}

func (e *Engine) pendingSlice(kind cache.Kind) *[]*fetchItem {
	if kind == cache.Previews {
		return &e.pendingPreviews
	}
	return &e.pendingThumbs
}

func (e *Engine) notifyPendingSpaceLocked() {
	if e.pendingSpaceCh != nil {
		close(e.pendingSpaceCh)
		e.pendingSpaceCh = make(chan struct{})
	}
}

func (e *Engine) stopCoalesceTimerLocked() {
	if e.coalesceTimer != nil {
		e.coalesceTimer.Stop()
		e.coalesceTimer = nil
		e.coalesceGen++
	}
}

func (e *Engine) onCoalesceTimer(gen uint64) {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.closed || e.ctx.Err() != nil || e.coalesceTimer == nil || e.coalesceGen != gen {
		return
	}
	e.coalesceTimer = nil
	e.maybeDispatchLocked(true)
}

// fetchSharedRender joins or enqueues a coalesced shared fetch for a Render caller.
// It returns:
//   - (handle, outcomeHit, nil) on a verified shared hit (already written to local cache),
//   - (nil, outcomeMiss, err) on a genuine shared miss (missing/stale/corrupt),
//   - (nil, outcomeUnset, nil) if the shared volume became unset before dispatch,
//   - (nil, outcomeErr, err) on offline, stalled, canceled, interrupted, or I/O errors.
func (e *Engine) fetchSharedRender(rctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, fetchOutcome, error) {
	key := fetchKey{kind: kind, sha: a.SHA(), rev: a.EditRev}
	rel, err := RelPath(kind, key.sha)
	if err != nil {
		return nil, outcomeErr, err
	}

	it, err := e.attachRenderItem(rctx, key, a.SHA256, rel)
	if err != nil {
		return nil, outcomeErr, err
	}

	select {
	case <-it.done:
	case <-rctx.Done():
	}

	e.mu.Lock()
	if it.state != stateDone {
		// Caller canceled before the item resolved.
		it.renderWaiters--
		it.totalWaiters--
		cancelFn := e.onZeroWaitersLocked(it)
		e.mu.Unlock()
		if cancelFn != nil {
			cancelFn()
		}
		return nil, outcomeErr, rctx.Err()
	}

	outcome := it.outcome
	resErr := it.err
	if outcome != outcomeHit {
		e.mu.Unlock()
		if rctx.Err() != nil {
			return nil, outcomeErr, rctx.Err()
		}
		return nil, outcome, resErr
	}

	// outcomeHit: we are accounted for in it.holdRefs so it.hold keeps the entry pinned.
	if rctx.Err() != nil {
		toRelease := e.releaseItemHoldLocked(it)
		e.mu.Unlock()
		if toRelease != nil {
			toRelease.Release()
		}
		return nil, outcomeErr, rctx.Err()
	}
	e.mu.Unlock()

	h, gerr := e.cache.Get(kind, cache.Key{SHA: key.sha, Rev: key.rev})

	e.mu.Lock()
	toRelease := e.releaseItemHoldLocked(it)
	e.mu.Unlock()
	if toRelease != nil {
		toRelease.Release()
	}
	if gerr != nil {
		return nil, outcomeErr, gerr
	}
	return h, outcomeHit, nil
}

func (e *Engine) releaseItemHoldLocked(it *fetchItem) *cache.Handle {
	if it.holdRefs <= 0 {
		return nil
	}
	it.holdRefs--
	if it.holdRefs == 0 {
		h := it.hold
		it.hold = nil
		return h
	}
	return nil
}

func (e *Engine) attachRenderItem(rctx context.Context, key fetchKey, sha [32]byte, rel string) (*fetchItem, error) {
	for {
		if err := rctx.Err(); err != nil {
			return nil, e.wrapCtxErr(err)
		}
		e.mu.Lock()
		if e.closed || e.ctx.Err() != nil {
			err := e.lifeErrLocked()
			e.mu.Unlock()
			return nil, err
		}
		if it := e.inflight[key]; it != nil && it.state != stateDone && it.state != stateDropped {
			it.renderWaiters++
			it.totalWaiters++
			e.mu.Unlock()
			return it, nil
		}
		if e.pendingCount >= e.cfg.MaxPendingFetches {
			spaceCh := e.pendingSpaceCh
			e.mu.Unlock()
			select {
			case <-spaceCh:
				continue
			case <-rctx.Done():
				return nil, e.wrapCtxErr(rctx.Err())
			}
		}
		it := &fetchItem{
			key:           key,
			assetSHA:      sha,
			rel:           rel,
			enqueuedAt:    time.Now(),
			state:         statePending,
			renderWaiters: 1,
			totalWaiters:  1,
			done:          make(chan struct{}),
		}
		e.inflight[key] = it
		q := e.pendingSlice(key.kind)
		*q = append(*q, it)
		e.pendingCount++
		e.maybeDispatchLocked(false)
		e.mu.Unlock()
		return it, nil
	}
}

type warmTarget struct {
	key fetchKey
	sha [32]byte
	rel string
}

// attachWarmItems adds up to a viewport's worth of missing thumbnails in one lock acquisition
// so they immediately coalesce into full batches.
func (e *Engine) attachWarmItems(targets []warmTarget) []*fetchItem {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.closed || e.ctx.Err() != nil {
		return nil
	}
	now := time.Now()
	attached := make([]*fetchItem, 0, len(targets))
	for _, t := range targets {
		if it := e.inflight[t.key]; it != nil && it.state != stateDone && it.state != stateDropped {
			it.totalWaiters++
			attached = append(attached, it)
			continue
		}
		if e.pendingCount >= e.cfg.MaxPendingFetches {
			e.maybeDispatchLocked(false)
			if e.pendingCount >= e.cfg.MaxPendingFetches {
				continue // best-effort warm respects the hard pending queue cap
			}
		}
		it := &fetchItem{
			key:          t.key,
			assetSHA:     t.sha,
			rel:          t.rel,
			enqueuedAt:   now,
			state:        statePending,
			totalWaiters: 1,
			done:         make(chan struct{}),
		}
		e.inflight[t.key] = it
		e.pendingThumbs = append(e.pendingThumbs, it)
		e.pendingCount++
		attached = append(attached, it)
	}
	if len(attached) > 0 {
		e.maybeDispatchLocked(false)
	}
	return attached
}

func (e *Engine) detachWarmItems(items []*fetchItem) {
	var cancels []context.CancelFunc
	e.mu.Lock()
	for _, it := range items {
		if it.state == stateDone || it.state == stateDropped {
			continue
		}
		it.totalWaiters--
		if fn := e.onZeroWaitersLocked(it); fn != nil {
			cancels = append(cancels, fn)
		}
	}
	e.mu.Unlock()
	for _, fn := range cancels {
		fn()
	}
}

// onZeroWaitersLocked cleans up it if it has no remaining waiters.
// If it belonged to an active batch whose remaining undelivered items now all have zero waiters,
// it cancels the batch and returns the batch's cancel func to invoke outside e.mu.
func (e *Engine) onZeroWaitersLocked(it *fetchItem) context.CancelFunc {
	if it.totalWaiters > 0 {
		return nil
	}
	switch it.state {
	case statePending:
		it.state = stateDropped
		if e.inflight[it.key] == it {
			delete(e.inflight, it.key)
		}
		e.pendingCount--
		e.compactPendingLocked(it.key.kind)
		e.notifyPendingSpaceLocked()
		if e.pendingCount == 0 {
			e.stopCoalesceTimerLocked()
		}
		return nil
	case stateRunning:
		return e.checkBatchCancelLocked(it.batch)
	default:
		return nil
	}
}

func (e *Engine) compactPendingLocked(kind cache.Kind) {
	q := e.pendingSlice(kind)
	s := *q
	out := s[:0]
	for _, it := range s {
		if it.state == statePending {
			out = append(out, it)
		}
	}
	clear(s[len(out):])
	*q = out
}

func (e *Engine) checkBatchCancelLocked(b *activeBatch) context.CancelFunc {
	if b == nil || b.canceled {
		return nil
	}
	for _, it := range b.items {
		if !it.delivered && it.state == stateRunning && it.totalWaiters > 0 {
			return nil
		}
	}
	b.canceled = true
	for _, it := range b.items {
		if !it.delivered && it.state == stateRunning {
			if e.inflight[it.key] == it {
				delete(e.inflight, it.key)
			}
			it.state = stateDone
			it.outcome = outcomeErr
			it.err = context.Canceled
			close(it.done)
		}
	}
	return b.cancel
}

func (e *Engine) maybeDispatchLocked(force bool) {
	if e.closed || e.ctx.Err() != nil {
		e.stopCoalesceTimerLocked()
		return
	}
	for {
		kind, ok := e.pickReadyKindLocked(force)
		if !ok {
			if e.pendingCount > 0 && e.coalesceTimer == nil && e.cfg.CoalesceWindow > 0 && len(e.batchSem) < cap(e.batchSem) {
				e.coalesceGen++
				gen := e.coalesceGen
				e.coalesceTimer = time.AfterFunc(e.cfg.CoalesceWindow, func() { e.onCoalesceTimer(gen) })
			}
			return
		}
		select {
		case e.batchSem <- struct{}{}:
		default:
			return
		}
		items := e.popBatchLocked(kind)
		if len(items) == 0 {
			<-e.batchSem
			return
		}
		bctx, bcancel := context.WithCancel(e.ctx)
		b := &activeBatch{
			kind:   kind,
			items:  items,
			ctx:    bctx,
			cancel: bcancel,
		}
		for _, it := range items {
			it.state = stateRunning
			it.batch = b
		}
		e.activeBatches[b] = struct{}{}
		if e.pendingCount == 0 {
			e.stopCoalesceTimerLocked()
		}
		e.wg.Add(1)
		go e.runBatch(b)
	}
}

func pendingStats(q []*fetchItem) (count int, hasRender bool, oldest time.Time) {
	for _, it := range q {
		if it.state != statePending {
			continue
		}
		if count == 0 || it.enqueuedAt.Before(oldest) {
			oldest = it.enqueuedAt
		}
		if it.renderWaiters > 0 {
			hasRender = true
		}
		count++
	}
	return count, hasRender, oldest
}

func (e *Engine) pickReadyKindLocked(force bool) (cache.Kind, bool) {
	tn, tRender, tOld := pendingStats(e.pendingThumbs)
	pn, pRender, pOld := pendingStats(e.pendingPreviews)

	tReady := tn > 0 && (force || e.cfg.CoalesceWindow <= 0 || tn >= e.cfg.ThumbBatchSize)
	pReady := pn > 0 && (force || e.cfg.CoalesceWindow <= 0 || pn >= e.cfg.PreviewBatchSize)

	switch {
	case tReady && pReady:
		if tRender != pRender {
			if tRender {
				return cache.Thumbs, true
			}
			return cache.Previews, true
		}
		if pOld.Before(tOld) {
			return cache.Previews, true
		}
		return cache.Thumbs, true
	case tReady:
		return cache.Thumbs, true
	case pReady:
		return cache.Previews, true
	default:
		return 0, false
	}
}

// popBatchLocked selects up to maxBatchSize(kind) items with unique relative paths,
// placing items with Render waiters ahead of Warm-only items while keeping FIFO order within each group.
func (e *Engine) popBatchLocked(kind cache.Kind) []*fetchItem {
	q := e.pendingSlice(kind)
	s := *q
	limit := e.maxBatchSize(kind)

	picked := make([]*fetchItem, 0, min(limit, len(s)))
	seenRel := make(map[string]struct{}, min(limit, len(s)))
	chosen := make([]bool, len(s))

	selectGroup := func(wantRender bool) {
		for i, it := range s {
			if len(picked) >= limit {
				return
			}
			if chosen[i] || it.state != statePending {
				continue
			}
			if (it.renderWaiters > 0) != wantRender {
				continue
			}
			if _, dup := seenRel[it.rel]; dup {
				continue
			}
			seenRel[it.rel] = struct{}{}
			chosen[i] = true
			picked = append(picked, it)
		}
	}

	selectGroup(true)
	selectGroup(false)

	if len(picked) == 0 {
		return nil
	}

	remaining := s[:0]
	for i, it := range s {
		if !chosen[i] && it.state == statePending {
			remaining = append(remaining, it)
		}
	}
	clear(s[len(remaining):])
	*q = remaining

	e.pendingCount -= len(picked)
	e.notifyPendingSpaceLocked()
	return picked
}

func (e *Engine) runBatch(b *activeBatch) {
	defer func() {
		b.cancel()
		<-e.batchSem
		e.mu.Lock()
		delete(e.activeBatches, b)
		e.finishBatchLocked(b)
		e.maybeDispatchLocked(true)
		e.mu.Unlock()
		e.wg.Done()
	}()

	if b.ctx.Err() != nil {
		b.finalErr = b.ctx.Err()
		return
	}

	vol := e.volume()
	if vol == nil || e.cfg.FetchBatch == nil {
		b.finalOutcome = outcomeUnset
		return
	}

	paths := make([]string, len(b.items))
	for i, it := range b.items {
		paths[i] = it.rel
	}

	err := e.cfg.FetchBatch(b.ctx, vol, paths, func(index int, data []byte, derr error) {
		e.handleDelivered(b, index, data, derr)
	})
	b.finalErr = err
}

func (e *Engine) handleDelivered(b *activeBatch, index int, data []byte, derr error) {
	if index < 0 || index >= len(b.items) {
		return
	}
	e.mu.Lock()
	it := b.items[index]
	if b.canceled || it.delivered || it.state != stateRunning {
		e.mu.Unlock()
		return
	}
	it.delivered = true
	e.mu.Unlock()

	if derr != nil {
		outcome := outcomeErr
		if isGenuineMissErr(derr) && e.ctx.Err() == nil {
			outcome = outcomeMiss
		}
		e.resolveDelivered(b, it, outcome, derr, nil)
		return
	}

	clean, verr := UnwrapJPEG(data, it.key.kind, it.assetSHA, it.key.rev)
	if verr != nil {
		e.resolveDelivered(b, it, outcomeMiss, verr, nil)
		return
	}

	tmpHandle, cerr := putCachePinned(e.cache, it.key.kind, cache.Key{SHA: it.key.sha, Rev: it.key.rev}, clean)
	if cerr != nil {
		e.resolveDelivered(b, it, outcomeErr, cerr, nil)
		return
	}

	e.resolveDelivered(b, it, outcomeHit, nil, tmpHandle)
}

func (e *Engine) resolveDelivered(b *activeBatch, it *fetchItem, outcome fetchOutcome, resErr error, tmpHandle *cache.Handle) {
	var releaseNow *cache.Handle
	e.mu.Lock()
	if it.state != stateDone {
		it.state = stateDone
		it.outcome = outcome
		it.err = resErr
		if outcome == outcomeHit && tmpHandle != nil {
			if it.renderWaiters > 0 {
				it.hold = tmpHandle
				it.holdRefs = it.renderWaiters
			} else {
				releaseNow = tmpHandle
			}
		}
		if e.inflight[it.key] == it {
			delete(e.inflight, it.key)
		}
		close(it.done)
	} else {
		releaseNow = tmpHandle
	}
	cancelFn := e.checkBatchCancelLocked(b)
	e.mu.Unlock()

	if releaseNow != nil {
		releaseNow.Release()
	}
	if cancelFn != nil {
		cancelFn()
	}
}

func (e *Engine) finishBatchLocked(b *activeBatch) {
	for _, it := range b.items {
		if it.state != stateRunning {
			continue
		}
		it.state = stateDone
		if b.finalOutcome == outcomeUnset {
			it.outcome = outcomeUnset
			it.err = nil
		} else {
			it.outcome = outcomeErr
			if b.finalErr != nil {
				it.err = b.finalErr
			} else {
				it.err = ErrInterrupted
			}
		}
		if e.inflight[it.key] == it {
			delete(e.inflight, it.key)
		}
		close(it.done)
	}
}

func (e *Engine) abortAllFetchesLocked(err error) []context.CancelFunc {
	e.stopCoalesceTimerLocked()
	var cancels []context.CancelFunc
	for b := range e.activeBatches {
		if !b.canceled {
			b.canceled = true
			cancels = append(cancels, b.cancel)
		}
	}
	failSlice := func(q *[]*fetchItem) {
		for _, it := range *q {
			if it.state == statePending {
				it.state = stateDone
				it.outcome = outcomeErr
				it.err = err
				if e.inflight[it.key] == it {
					delete(e.inflight, it.key)
				}
				close(it.done)
			}
		}
		clear(*q)
		*q = (*q)[:0]
	}
	failSlice(&e.pendingThumbs)
	failSlice(&e.pendingPreviews)
	e.pendingCount = 0
	e.notifyPendingSpaceLocked()
	return cancels
}

func putCachePinned(c *cache.Cache, kind cache.Kind, key cache.Key, data []byte) (*cache.Handle, error) {
	w, err := c.Create(kind, key)
	if err != nil {
		return nil, err
	}
	if _, err := w.Write(data); err != nil {
		w.Abort()
		return nil, err
	}
	return w.CommitPinned()
}
