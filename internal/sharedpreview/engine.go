package sharedpreview

import (
	"context"
	"errors"
	"fmt"
	"io"
	"sync"
	"sync/atomic"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
)

// Default bounds for coalescing, batching, fallback rendering, and async publication.
const (
	DefaultThumbBatchSize         = 32
	DefaultPreviewBatchSize       = 8
	DefaultMaxConcurrentBatches   = 2
	DefaultMaxWarmAssets          = 64
	DefaultMaxOriginalConcurrency = 2
	DefaultMaxPendingFetches      = 512
	DefaultMaxPublishQueue        = 256
	DefaultPublishWorkers         = 2
	DefaultCoalesceWindow         = 2 * time.Millisecond

	maxThumbBatchSize       = 32
	maxPreviewBatchSize     = 16
	maxConcurrentBatchesCap = 2
	smallPreviewCapBytes    = 10 << 20
)

var (
	// ErrClosed is returned when an operation runs after Close or after the library context ends.
	ErrClosed = errors.New("sharedpreview: engine closed")
	// ErrNoFallback is returned when original rendering is required but Fallback is nil.
	ErrNoFallback = errors.New("sharedpreview: fallback renderer not configured")
)

// Renderer is the narrow fallback interface satisfied by develop.Renditions.
type Renderer interface {
	Render(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error)
}

type embeddedRenderer interface {
	Embedded(ctx context.Context, a catalog.Asset) (*cache.Handle, error)
}

// Config configures one per-library shared rendition Engine.
type Config struct {
	// Cache is the local SSD cache (required).
	Cache *cache.Cache

	// Fallback renders missing renditions from originals (e.g. develop.Renditions).
	Fallback Renderer

	// Volume returns the active shared-preview volume, or nil when unset.
	Volume func() fsx.Volume

	// Lookup reads the current catalog asset by ID to verify identity and edit_rev before write.
	Lookup func(ctx context.Context, id int64) (catalog.Asset, error)

	// FetchBatch progressively fetches verified binary JPEGs for paths from v.
	FetchBatch func(ctx context.Context, v fsx.Volume, paths []string, deliver func(index int, data []byte, err error)) error

	// ReplacePreview atomically writes data to rel on v, creating parent directories.
	ReplacePreview func(ctx context.Context, v fsx.Volume, rel string, data []byte) error

	// Logf optionally logs background publication failures.
	Logf func(format string, args ...any)

	// Optional bounded tuning knobs (zero uses defaults; CoalesceWindow < 0 disables delay).
	ThumbBatchSize         int
	PreviewBatchSize       int
	MaxConcurrentBatches   int
	MaxOriginalConcurrency int
	MaxPendingFetches      int
	MaxPublishQueue        int
	PublishWorkers         int
	CoalesceWindow         time.Duration
}

func (c *Config) applyDefaults() error {
	if c.Cache == nil {
		return errors.New("sharedpreview: Config.Cache is nil")
	}
	if c.ThumbBatchSize <= 0 {
		c.ThumbBatchSize = DefaultThumbBatchSize
	} else if c.ThumbBatchSize > maxThumbBatchSize {
		c.ThumbBatchSize = maxThumbBatchSize
	}
	if c.PreviewBatchSize <= 0 {
		c.PreviewBatchSize = DefaultPreviewBatchSize
	} else if c.PreviewBatchSize > maxPreviewBatchSize {
		c.PreviewBatchSize = maxPreviewBatchSize
	}
	if c.PreviewBatchSize > c.ThumbBatchSize {
		c.PreviewBatchSize = c.ThumbBatchSize
	}
	if c.MaxConcurrentBatches <= 0 {
		c.MaxConcurrentBatches = DefaultMaxConcurrentBatches
	} else if c.MaxConcurrentBatches > maxConcurrentBatchesCap {
		c.MaxConcurrentBatches = maxConcurrentBatchesCap
	}
	if c.MaxOriginalConcurrency <= 0 {
		c.MaxOriginalConcurrency = DefaultMaxOriginalConcurrency
	}
	if c.MaxPendingFetches <= 0 {
		c.MaxPendingFetches = DefaultMaxPendingFetches
	}
	if c.MaxPublishQueue <= 0 {
		c.MaxPublishQueue = DefaultMaxPublishQueue
	}
	if c.PublishWorkers <= 0 {
		c.PublishWorkers = DefaultPublishWorkers
	}
	switch {
	case c.CoalesceWindow == 0:
		c.CoalesceWindow = DefaultCoalesceWindow
	case c.CoalesceWindow < 0:
		c.CoalesceWindow = 0
	}
	return nil
}

// Engine coordinates local cache, shared preview volume, and fallback original rendering
// for a single open library lifecycle.
type Engine struct {
	cfg    Config
	cache  *cache.Cache
	ctx    context.Context
	cancel context.CancelFunc
	stopCB func() bool
	wg     sync.WaitGroup

	batchSem    chan struct{}
	fallbackSem chan struct{}

	// Batch coalescing and lifecycle state.
	mu              sync.Mutex
	closed          bool
	inflight        map[fetchKey]*fetchItem
	pendingThumbs   []*fetchItem
	pendingPreviews []*fetchItem
	pendingCount    int
	pendingSpaceCh  chan struct{}
	coalesceTimer   *time.Timer
	coalesceGen     uint64
	activeBatches   map[*activeBatch]struct{}

	// Coalesced fallback rendering state (single-flight per kind/sha/rev).
	fbMu      sync.Mutex
	fbFlights map[fetchKey]*fallbackFlight

	// Per-asset serialization locks (keyed by asset SHA).
	lockMu     sync.Mutex
	assetLocks map[string]*keyLock

	// Bounded async publish queue.
	pubMu        sync.Mutex
	pubClosed    bool
	pubMap       map[string]*publishJob
	pubOrder     []string
	pubWake      chan struct{}
	droppedCount atomic.Int64
}

type keyLock struct {
	ch   chan struct{}
	refs int
}

type fallbackFlight struct {
	done     chan struct{}
	cancel   context.CancelFunc
	waiters  int
	hold     *cache.Handle
	holdRefs int
	err      error
	finished bool
}

type publishJob struct {
	asset         catalog.Asset
	wantThumb     bool
	wantPreview   bool
	renderMissing bool
	thumbBytes    []byte
	previewBytes  []byte
}

// New creates a shared rendition Engine bound to the per-library lifetime ctx.
// Call Close when shutting down or switching libraries.
func New(ctx context.Context, cfg Config) (*Engine, error) {
	if err := cfg.applyDefaults(); err != nil {
		return nil, err
	}
	if ctx == nil {
		ctx = context.Background()
	}
	lifeCtx, cancel := context.WithCancel(ctx)
	e := &Engine{
		cfg:            cfg,
		cache:          cfg.Cache,
		ctx:            lifeCtx,
		cancel:         cancel,
		batchSem:       make(chan struct{}, cfg.MaxConcurrentBatches),
		fallbackSem:    make(chan struct{}, cfg.MaxOriginalConcurrency),
		inflight:       make(map[fetchKey]*fetchItem),
		pendingSpaceCh: make(chan struct{}),
		activeBatches:  make(map[*activeBatch]struct{}),
		fbFlights:      make(map[fetchKey]*fallbackFlight),
		assetLocks:     make(map[string]*keyLock),
		pubMap:         make(map[string]*publishJob),
		pubWake:        make(chan struct{}, 1),
	}
	e.stopCB = context.AfterFunc(lifeCtx, e.onLifeDone)
	if lifeCtx.Err() == nil {
		for i := 0; i < cfg.PublishWorkers; i++ {
			e.wg.Add(1)
			go e.publishWorker()
		}
	}
	return e, nil
}

// Close stops all background work, cancels in-flight batches and renders, and waits for
// engine goroutines to exit. It is safe to call multiple times.
func (e *Engine) Close() error {
	e.mu.Lock()
	already := e.closed
	e.closed = true
	cancels := e.abortAllFetchesLocked(ErrClosed)
	e.mu.Unlock()

	if !already {
		e.pubMu.Lock()
		e.pubClosed = true
		clear(e.pubMap)
		e.pubOrder = nil
		e.pubMu.Unlock()

		e.cancel()
		for _, fn := range cancels {
			fn()
		}
		e.wakePublish()
	}
	e.wg.Wait()
	if e.stopCB != nil {
		e.stopCB()
	}
	return nil
}

func (e *Engine) onLifeDone() {
	e.mu.Lock()
	cancels := e.abortAllFetchesLocked(e.lifeErrLocked())
	e.mu.Unlock()

	e.pubMu.Lock()
	clear(e.pubMap)
	e.pubOrder = nil
	e.pubMu.Unlock()

	for _, fn := range cancels {
		fn()
	}
	e.wakePublish()
}

func (e *Engine) lifeErrLocked() error {
	if e.closed {
		return ErrClosed
	}
	if err := e.ctx.Err(); err != nil {
		return err
	}
	return ErrClosed
}

func (e *Engine) lifeErr() error {
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.lifeErrLocked()
}

func (e *Engine) wrapCtxErr(err error) error {
	if e.ctx.Err() != nil {
		return e.lifeErr()
	}
	return err
}

func (e *Engine) volume() fsx.Volume {
	if e.cfg.Volume == nil {
		return nil
	}
	return e.cfg.Volume()
}

func linkContext(parent, life context.Context) (context.Context, context.CancelFunc) {
	if parent == nil {
		parent = context.Background()
	}
	ctx, cancel := context.WithCancel(parent)
	stop := context.AfterFunc(life, cancel)
	return ctx, func() {
		stop()
		cancel()
	}
}

func (e *Engine) goTrack(fn func()) bool {
	e.mu.Lock()
	if e.closed || e.ctx.Err() != nil {
		e.mu.Unlock()
		return false
	}
	e.wg.Add(1)
	e.mu.Unlock()
	go func() {
		defer e.wg.Done()
		fn()
	}()
	return true
}

// Render returns a pinned handle to kind (cache.Thumbs or cache.Previews) for asset a.
// Lookup order is local cache -> shared preview volume -> fallback original renderer.
// Original rendering runs only when the shared volume is unset or returns a genuine miss
// (missing, stale, or corrupt), never when offline, stalled, interrupted, or canceled.
func (e *Engine) Render(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error) {
	if kind != cache.Thumbs && kind != cache.Previews {
		return nil, fmt.Errorf("%w: kind %s", ErrUnsupported, kind)
	}
	if e.ctx.Err() != nil {
		return nil, e.lifeErr()
	}
	if ctx != nil && ctx.Err() != nil {
		return nil, ctx.Err()
	}
	if !Supported(a) {
		return nil, ErrUnsupported
	}

	rctx, cancel := linkContext(ctx, e.ctx)
	defer cancel()

	key := cache.Key{SHA: a.SHA(), Rev: a.EditRev}

	// 1. Local cache hit.
	if h, err := e.cache.Get(kind, key); err == nil {
		return h, nil
	} else if !errors.Is(err, cache.ErrNotFound) {
		return nil, err
	}

	// 2. Shared volume lookup when configured.
	sharedActive := e.volume() != nil && e.cfg.FetchBatch != nil
	sharedMissed := false
	if sharedActive {
		h, outcome, err := e.fetchSharedRender(rctx, kind, a)
		switch outcome {
		case outcomeHit:
			return h, nil
		case outcomeMiss:
			sharedMissed = true
		case outcomeUnset:
			// Volume became unset before batch dispatch; fall back without publishing.
			sharedActive = false
		default:
			if rctx.Err() != nil {
				return nil, e.wrapCtxErr(rctx.Err())
			}
			return nil, err
		}
	}

	if err := rctx.Err(); err != nil {
		return nil, e.wrapCtxErr(err)
	}

	// 3. Fallback original render (only when unset or genuine shared miss).
	if !CanGenerate(a) {
		return nil, ErrUnsupported
	}
	if e.cfg.Fallback == nil {
		return nil, ErrNoFallback
	}

	// Re-check local cache in case another request filled it while we waited.
	if h, err := e.cache.Get(kind, key); err == nil {
		if sharedMissed {
			e.enqueueRenderPublish(a, kind, h)
		}
		return h, nil
	}

	h, err := e.renderFallback(rctx, kind, a)
	if err != nil {
		return nil, err
	}
	if sharedMissed && e.volume() != nil && e.cfg.ReplacePreview != nil {
		e.enqueueRenderPublish(a, kind, h)
	}
	return h, nil
}

// Embedded delegates camera-embedded JPEG retrieval to the fallback renderer when it
// supports Embedded (such as develop.Renditions), allowing *Engine to satisfy
// libraryapi.Renditions directly.
func (e *Engine) Embedded(ctx context.Context, a catalog.Asset) (*cache.Handle, error) {
	if e.ctx.Err() != nil {
		return nil, e.lifeErr()
	}
	if ctx != nil && ctx.Err() != nil {
		return nil, ctx.Err()
	}
	emb, ok := e.cfg.Fallback.(embeddedRenderer)
	if !ok || emb == nil {
		return nil, ErrNoFallback
	}
	rctx, cancel := linkContext(ctx, e.ctx)
	defer cancel()
	return emb.Embedded(rctx, a)
}

// Warm prefetches shared thumbnails into the local cache for up to 64 viewport assets.
// It performs shared thumbnail reads only, never touches originals, coalesces with Render
// and concurrent Warm calls, caches progressively per part, and returns once complete or canceled.
func (e *Engine) Warm(ctx context.Context, assets []catalog.Asset) {
	if len(assets) == 0 || e.ctx.Err() != nil {
		return
	}
	if ctx != nil && ctx.Err() != nil {
		return
	}
	if e.volume() == nil || e.cfg.FetchBatch == nil {
		return
	}

	wctx, cancel := linkContext(ctx, e.ctx)
	defer cancel()

	if len(assets) > DefaultMaxWarmAssets {
		assets = assets[:DefaultMaxWarmAssets]
	}

	seen := make(map[fetchKey]struct{}, len(assets))
	targets := make([]warmTarget, 0, len(assets))
	for _, a := range assets {
		if wctx.Err() != nil {
			return
		}
		if !Supported(a) {
			continue
		}
		sha := a.SHA()
		fk := fetchKey{kind: cache.Thumbs, sha: sha, rev: a.EditRev}
		if _, dup := seen[fk]; dup {
			continue
		}
		seen[fk] = struct{}{}
		if e.cache.Contains(cache.Thumbs, cache.Key{SHA: sha, Rev: a.EditRev}) {
			continue
		}
		rel, err := RelPath(cache.Thumbs, sha)
		if err != nil {
			continue
		}
		targets = append(targets, warmTarget{key: fk, sha: a.SHA256, rel: rel})
	}
	if len(targets) == 0 {
		return
	}

	items := e.attachWarmItems(targets)
	if len(items) == 0 {
		return
	}
	for i, it := range items {
		if wctx.Err() != nil {
			e.detachWarmItems(items[i:])
			return
		}
		select {
		case <-it.done:
		case <-wctx.Done():
			e.detachWarmItems(items[i:])
			return
		}
	}
}

// Ensure ensures both shared objects (thumbnail and preview) exist and are fresh for a.
// It serializes per asset, checks existing remote objects when needed, skips already-current
// objects, reuses local cache entries before rendering missing ones, and rechecks the current
// catalog identity and edit revision before every write so older jobs cannot overwrite newer ones.
func (e *Engine) Ensure(ctx context.Context, a catalog.Asset) error {
	if e.ctx.Err() != nil {
		return e.lifeErr()
	}
	if ctx != nil && ctx.Err() != nil {
		return ctx.Err()
	}
	if !Supported(a) {
		return nil
	}
	if e.volume() == nil || e.cfg.ReplacePreview == nil {
		return nil
	}

	rctx, cancel := linkContext(ctx, e.ctx)
	defer cancel()

	unlock, err := e.lockAsset(rctx, a.SHA())
	if err != nil {
		return e.wrapCtxErr(err)
	}
	defer unlock()

	current, err := e.verifyCurrentCatalog(rctx, a)
	if err != nil {
		return err
	}
	if !current {
		return nil
	}

	vol := e.volume()
	if vol == nil {
		return nil
	}

	needThumb, needPreview, err := e.checkRemoteFreshness(rctx, vol, a)
	if err != nil {
		return err
	}
	if !needThumb && !needPreview {
		return nil
	}

	if needThumb {
		if err := e.ensureOneLocked(rctx, a, cache.Thumbs, true, nil); err != nil {
			return err
		}
	}
	if needPreview {
		if err := e.ensureOneLocked(rctx, a, cache.Previews, true, nil); err != nil {
			return err
		}
	}
	return nil
}

// Schedule enqueues a non-blocking, deduplicated async Ensure for post-import or post-edit updates.
func (e *Engine) Schedule(a catalog.Asset) {
	if !Supported(a) || e.ctx.Err() != nil {
		return
	}
	if e.volume() == nil || e.cfg.ReplacePreview == nil {
		return
	}
	e.enqueuePublish(publishJob{
		asset:         a,
		wantThumb:     true,
		wantPreview:   true,
		renderMissing: true,
	})
}

func (e *Engine) enqueueRenderPublish(a catalog.Asset, kind cache.Kind, h *cache.Handle) {
	if e.ctx.Err() != nil || e.volume() == nil || e.cfg.ReplacePreview == nil {
		return
	}
	job := publishJob{asset: a}
	var captured []byte
	if capBytes := e.cache.Cap(kind); capBytes >= 0 && capBytes < smallPreviewCapBytes {
		// Evictable cache with zero or tiny cap: capture bytes while handle is pinned.
		if b, err := readHandleBytes(h); err == nil {
			captured = b
		}
	}
	if kind == cache.Thumbs {
		job.wantThumb = true
		job.thumbBytes = captured
	} else {
		job.wantPreview = true
		job.previewBytes = captured
	}
	e.enqueuePublish(job)
}

func (e *Engine) enqueuePublish(job publishJob) {
	sha := job.asset.SHA()
	e.pubMu.Lock()
	if e.pubClosed || e.ctx.Err() != nil {
		e.pubMu.Unlock()
		return
	}
	if existing, ok := e.pubMap[sha]; ok {
		if job.asset.EditRev > existing.asset.EditRev || job.asset.ID != existing.asset.ID {
			existing.asset = job.asset
			existing.thumbBytes = job.thumbBytes
			existing.previewBytes = job.previewBytes
		} else {
			if len(job.thumbBytes) > 0 {
				existing.thumbBytes = job.thumbBytes
			}
			if len(job.previewBytes) > 0 {
				existing.previewBytes = job.previewBytes
			}
		}
		existing.wantThumb = existing.wantThumb || job.wantThumb
		existing.wantPreview = existing.wantPreview || job.wantPreview
		existing.renderMissing = existing.renderMissing || job.renderMissing
		e.pubMu.Unlock()
		e.wakePublish()
		return
	}

	if len(e.pubOrder) >= e.cfg.MaxPublishQueue {
		oldest := e.pubOrder[0]
		copy(e.pubOrder, e.pubOrder[1:])
		e.pubOrder[len(e.pubOrder)-1] = ""
		e.pubOrder = e.pubOrder[:len(e.pubOrder)-1]
		delete(e.pubMap, oldest)
		e.droppedCount.Add(1)
	}
	cp := job
	e.pubMap[sha] = &cp
	e.pubOrder = append(e.pubOrder, sha)
	e.pubMu.Unlock()
	e.wakePublish()
}

func (e *Engine) wakePublish() {
	select {
	case e.pubWake <- struct{}{}:
	default:
	}
}

func (e *Engine) popPublish() (publishJob, bool) {
	e.pubMu.Lock()
	defer e.pubMu.Unlock()
	if e.pubClosed || len(e.pubOrder) == 0 {
		return publishJob{}, false
	}
	sha := e.pubOrder[0]
	copy(e.pubOrder, e.pubOrder[1:])
	e.pubOrder[len(e.pubOrder)-1] = ""
	e.pubOrder = e.pubOrder[:len(e.pubOrder)-1]
	job := e.pubMap[sha]
	delete(e.pubMap, sha)
	if job == nil {
		return publishJob{}, false
	}
	return *job, true
}

func (e *Engine) publishWorker() {
	defer e.wg.Done()
	for {
		if e.ctx.Err() != nil {
			return
		}
		job, ok := e.popPublish()
		if !ok {
			select {
			case <-e.ctx.Done():
				return
			case <-e.pubWake:
				continue
			}
		}
		if err := e.runPublishJob(job); err != nil && e.ctx.Err() == nil && e.cfg.Logf != nil {
			e.cfg.Logf("sharedpreview: async publish asset %d (%s rev %d): %v",
				job.asset.ID, job.asset.SHA()[:8], job.asset.EditRev, err)
		}
	}
}

func (e *Engine) runPublishJob(job publishJob) error {
	if job.renderMissing {
		return e.Ensure(e.ctx, job.asset)
	}
	if e.ctx.Err() != nil || !Supported(job.asset) || e.volume() == nil || e.cfg.ReplacePreview == nil {
		return nil
	}
	unlock, err := e.lockAsset(e.ctx, job.asset.SHA())
	if err != nil {
		return err
	}
	defer unlock()

	current, err := e.verifyCurrentCatalog(e.ctx, job.asset)
	if err != nil || !current {
		return err
	}
	if job.wantThumb {
		if err := e.ensureOneLocked(e.ctx, job.asset, cache.Thumbs, false, job.thumbBytes); err != nil {
			return err
		}
	}
	if job.wantPreview {
		if err := e.ensureOneLocked(e.ctx, job.asset, cache.Previews, false, job.previewBytes); err != nil {
			return err
		}
	}
	return nil
}

// checkRemoteFreshness inspects both shared paths in one FetchBatch (sharing the global
// MaxConcurrentBatches limit). It reports which objects still need to be uploaded.
func (e *Engine) checkRemoteFreshness(rctx context.Context, vol fsx.Volume, a catalog.Asset) (needThumb, needPreview bool, err error) {
	if e.cfg.FetchBatch == nil {
		return true, true, nil
	}
	sha := a.SHA()
	thumbRel, err := RelPath(cache.Thumbs, sha)
	if err != nil {
		return false, false, err
	}
	prevRel, err := RelPath(cache.Previews, sha)
	if err != nil {
		return false, false, err
	}

	select {
	case e.batchSem <- struct{}{}:
	case <-rctx.Done():
		return false, false, e.wrapCtxErr(rctx.Err())
	}
	defer func() {
		<-e.batchSem
		e.mu.Lock()
		e.maybeDispatchLocked(true)
		e.mu.Unlock()
	}()

	kinds := [2]cache.Kind{cache.Thumbs, cache.Previews}
	paths := []string{thumbRel, prevRel}

	var mu sync.Mutex
	var delivered [2]bool
	var need [2]bool
	var itemErr [2]error

	batchErr := e.cfg.FetchBatch(rctx, vol, paths, func(index int, data []byte, derr error) {
		if index < 0 || index > 1 {
			return
		}
		mu.Lock()
		if delivered[index] {
			mu.Unlock()
			return
		}
		delivered[index] = true
		mu.Unlock()

		var isNeed bool
		var failErr error
		if derr != nil {
			if isGenuineMissErr(derr) && rctx.Err() == nil {
				isNeed = true
			} else {
				failErr = derr
			}
		} else {
			if _, verr := UnwrapJPEG(data, kinds[index], a.SHA256, a.EditRev); verr != nil {
				isNeed = true
			}
		}

		mu.Lock()
		need[index] = isNeed
		itemErr[index] = failErr
		mu.Unlock()
	})

	if rctx.Err() != nil {
		return false, false, e.wrapCtxErr(rctx.Err())
	}
	for i := 0; i < 2; i++ {
		if !delivered[i] {
			if batchErr != nil {
				return false, false, batchErr
			}
			return false, false, ErrInterrupted
		}
		if itemErr[i] != nil {
			return false, false, itemErr[i]
		}
	}
	return need[0], need[1], nil
}

// ensureOneLocked prepares and uploads a single rendition kind while holding the per-asset lock.
func (e *Engine) ensureOneLocked(rctx context.Context, a catalog.Asset, kind cache.Kind, allowRender bool, fallbackBytes []byte) error {
	if err := rctx.Err(); err != nil {
		return e.wrapCtxErr(err)
	}
	sha := a.SHA()
	key := cache.Key{SHA: sha, Rev: a.EditRev}

	var raw []byte
	// 1. Reuse local cache when present and structurally valid.
	if h, err := e.cache.Get(kind, key); err == nil {
		b, rerr := readHandleBytes(h)
		h.Release()
		if rerr == nil && isValidRawJPEG(b) {
			raw = b
		}
	} else if !errors.Is(err, cache.ErrNotFound) {
		return err
	}

	// 2. Use captured bytes if provided (e.g. cap == 0 Render fallback publish).
	if raw == nil && len(fallbackBytes) > 0 && isValidRawJPEG(fallbackBytes) {
		raw = fallbackBytes
	}

	// 3. Render missing rendition when allowed and supported.
	if raw == nil {
		if !allowRender || !CanGenerate(a) {
			return nil
		}
		if e.cfg.Fallback == nil {
			return ErrNoFallback
		}
		h, err := e.renderFallback(rctx, kind, a)
		if err != nil {
			// If the asset was edited or removed concurrently, skip cleanly rather than failing backfill.
			if rctx.Err() == nil {
				if cur, lerr := e.verifyCurrentCatalog(rctx, a); lerr == nil && !cur {
					return nil
				}
			}
			return err
		}
		b, rerr := readHandleBytes(h)
		h.Release()
		if rerr != nil {
			return rerr
		}
		raw = b
	}

	wrapped, err := WrapJPEG(raw, Meta{
		SHA:           a.SHA256,
		Kind:          kind,
		EditRev:       a.EditRev,
		FormatVersion: FormatVersion,
	})
	if err != nil {
		return err
	}

	// Recheck catalog identity + edit_rev immediately before publishing.
	current, err := e.verifyCurrentCatalog(rctx, a)
	if err != nil {
		return err
	}
	if !current {
		return nil
	}
	if err := rctx.Err(); err != nil {
		return e.wrapCtxErr(err)
	}
	vol := e.volume()
	if vol == nil || e.cfg.ReplacePreview == nil {
		return nil
	}
	rel, err := RelPath(kind, sha)
	if err != nil {
		return err
	}
	return e.cfg.ReplacePreview(rctx, vol, rel, wrapped)
}

func (e *Engine) verifyCurrentCatalog(ctx context.Context, a catalog.Asset) (bool, error) {
	if e.cfg.Lookup == nil {
		return true, nil
	}
	cur, err := e.cfg.Lookup(ctx, a.ID)
	if err != nil {
		var nf *catalog.NotFoundError
		if errors.As(err, &nf) {
			return false, nil
		}
		return false, err
	}
	if cur.ID != a.ID || cur.SHA256 != a.SHA256 || cur.EditRev != a.EditRev || !Supported(cur) {
		return false, nil
	}
	return true, nil
}

func (e *Engine) lockAsset(ctx context.Context, sha string) (func(), error) {
	e.lockMu.Lock()
	kl := e.assetLocks[sha]
	if kl == nil {
		kl = &keyLock{ch: make(chan struct{}, 1)}
		e.assetLocks[sha] = kl
	}
	kl.refs++
	e.lockMu.Unlock()

	select {
	case kl.ch <- struct{}{}:
		return func() {
			<-kl.ch
			e.lockMu.Lock()
			kl.refs--
			if kl.refs == 0 {
				delete(e.assetLocks, sha)
			}
			e.lockMu.Unlock()
		}, nil
	case <-ctx.Done():
		e.lockMu.Lock()
		kl.refs--
		if kl.refs == 0 {
			delete(e.assetLocks, sha)
		}
		e.lockMu.Unlock()
		return nil, ctx.Err()
	}
}

// renderFallback coalesces concurrent original renders for the same (kind, sha, rev)
// under the bounded fallbackSem and cancels the render if all waiters cancel.
func (e *Engine) renderFallback(rctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error) {
	fk := fetchKey{kind: kind, sha: a.SHA(), rev: a.EditRev}
	cacheKey := cache.Key{SHA: fk.sha, Rev: fk.rev}

	e.fbMu.Lock()
	f := e.fbFlights[fk]
	isLeader := false
	if f == nil {
		fbCtx, fbCancel := context.WithCancel(e.ctx)
		f = &fallbackFlight{
			done:    make(chan struct{}),
			cancel:  fbCancel,
			waiters: 1,
		}
		e.fbFlights[fk] = f
		isLeader = true
		e.fbMu.Unlock()

		started := e.goTrack(func() {
			e.runFallbackFlight(fbCtx, fk, a, f)
		})
		if !started {
			fbCancel()
			lerr := e.lifeErr()
			e.fbMu.Lock()
			if !f.finished {
				f.finished = true
				f.err = lerr
				if e.fbFlights[fk] == f {
					delete(e.fbFlights, fk)
				}
				close(f.done)
			}
			e.fbMu.Unlock()
		}
	} else {
		f.waiters++
		e.fbMu.Unlock()
	}
	_ = isLeader

	select {
	case <-f.done:
	case <-rctx.Done():
	}

	e.fbMu.Lock()
	if !f.finished {
		f.waiters--
		var cancelFn context.CancelFunc
		if f.waiters == 0 {
			if e.fbFlights[fk] == f {
				delete(e.fbFlights, fk)
			}
			cancelFn = f.cancel
		}
		e.fbMu.Unlock()
		if cancelFn != nil {
			cancelFn()
		}
		return nil, e.wrapCtxErr(rctx.Err())
	}

	if f.err != nil {
		err := f.err
		e.fbMu.Unlock()
		if rctx.Err() != nil {
			return nil, e.wrapCtxErr(rctx.Err())
		}
		return nil, err
	}

	// Succeeded: we hold a stake in f.holdRefs keeping f.hold pinned.
	if rctx.Err() != nil {
		toRelease := releaseFallbackHoldLocked(f)
		e.fbMu.Unlock()
		if toRelease != nil {
			toRelease.Release()
		}
		return nil, e.wrapCtxErr(rctx.Err())
	}
	e.fbMu.Unlock()

	h, gerr := e.cache.Get(kind, cacheKey)

	e.fbMu.Lock()
	toRelease := releaseFallbackHoldLocked(f)
	e.fbMu.Unlock()
	if toRelease != nil {
		toRelease.Release()
	}
	return h, gerr
}

func releaseFallbackHoldLocked(f *fallbackFlight) *cache.Handle {
	if f.holdRefs <= 0 {
		return nil
	}
	f.holdRefs--
	if f.holdRefs == 0 {
		h := f.hold
		f.hold = nil
		return h
	}
	return nil
}

func (e *Engine) runFallbackFlight(fbCtx context.Context, fk fetchKey, a catalog.Asset, f *fallbackFlight) {
	defer f.cancel()

	var (
		h   *cache.Handle
		err error
	)

	select {
	case e.fallbackSem <- struct{}{}:
		defer func() { <-e.fallbackSem }()
		if fbCtx.Err() != nil {
			err = fbCtx.Err()
		} else if existing, gerr := e.cache.Get(fk.kind, cache.Key{SHA: fk.sha, Rev: fk.rev}); gerr == nil {
			h = existing
		} else {
			h, err = e.cfg.Fallback.Render(fbCtx, fk.kind, a)
			if err == nil && h == nil {
				err = errors.New("sharedpreview: fallback renderer returned nil handle")
			}
		}
	case <-fbCtx.Done():
		err = fbCtx.Err()
	}

	var releaseNow *cache.Handle
	e.fbMu.Lock()
	f.finished = true
	f.err = err
	if err == nil && h != nil {
		if f.waiters > 0 {
			f.hold = h
			f.holdRefs = f.waiters
		} else {
			releaseNow = h
		}
	}
	if e.fbFlights[fk] == f {
		delete(e.fbFlights, fk)
	}
	close(f.done)
	e.fbMu.Unlock()

	if releaseNow != nil {
		releaseNow.Release()
	}
}

func readHandleBytes(h *cache.Handle) ([]byte, error) {
	f, err := h.Open()
	if err != nil {
		return nil, err
	}
	defer f.Close()
	return io.ReadAll(f)
}

func isValidRawJPEG(b []byte) bool {
	if _, err := scanJPEGHeaders(b); err != nil {
		return false
	}
	return validateCleanJPEG(b) == nil
}
