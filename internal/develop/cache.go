package develop

import (
	"context"
	"encoding/json"
	"errors"
	"sort"
	"sync"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
)

// ---- source cache -------------------------------------------------------------------------

// sourceEntry is one opened original: the okp_image and what was read from it once. It lives
// while a session or a base references it; the last release closes the image and drops the
// original's pin.
type sourceEntry struct {
	key    string
	refs   int                // guarded by sourceCache.mu
	cancel context.CancelFunc // child of Module.ctx; cancel only after the last reference leaves
	done   chan struct{}

	// Set before done is closed, read-only afterwards.
	err      error
	orig     Original
	img      *imaging.Image
	info     imaging.ImageInfo
	defaults []byte            // full JSON image defaults (okp_params_default)
	wbAsShot *wbPair           // nil when the file has none (meta wb_as_shot)
	proxy    *imaging.ProxyKey // set when img was opened from a proxy (WP-E3)
}

// wbPair is the as-shot white balance of the metadata JSON. The numbers are kept as the core
// wrote them: they are the exact float32 values for which wb custom renders as as_shot
// (docs/API.md capabilities.wb_as_shot), so they pass through without a float round trip.
type wbPair struct {
	Temp json.Number `json:"temp"`
	Tint json.Number `json:"tint"`
}

// wait blocks until the original is open or failed.
func (e *sourceEntry) wait(ctx context.Context) error {
	select {
	case <-e.done:
		return e.err
	case <-ctx.Done():
		return context.Cause(ctx)
	}
}

func (e *sourceEntry) isDone() bool {
	select {
	case <-e.done:
		return true
	default:
		return false
	}
}

type sourceCache struct {
	m       *Module
	mu      sync.Mutex
	entries map[string]*sourceEntry
}

func newSourceCache(m *Module) *sourceCache {
	return &sourceCache{m: m, entries: map[string]*sourceEntry{}}
}

var errModuleClosed = errors.New("develop: shutting down")

// get returns a referenced entry for key, starting to open it with acquire when it is new. It
// does not wait for the open; use wait. The acquire runs under a child of Module.ctx that is
// canceled only when Module.Close runs or the last reference leaves while the open is in flight.
func (c *sourceCache) get(key string, acquire func(ctx context.Context) (Original, error)) *sourceEntry {
	c.mu.Lock()
	defer c.mu.Unlock()
	if e := c.entries[key]; e != nil {
		e.refs++
		return e
	}
	e := &sourceEntry{key: key, refs: 1, done: make(chan struct{})}
	c.m.mu.Lock()
	closed := c.m.closed || c.m.ctx.Err() != nil
	if !closed {
		c.m.wg.Add(1)
	}
	c.m.mu.Unlock()
	if closed {
		e.err = errModuleClosed
		close(e.done)
		return e
	}
	c.entries[key] = e
	ctx, cancel := context.WithCancel(c.m.ctx)
	e.cancel = cancel
	go c.open(ctx, e, acquire)
	return e
}

func (c *sourceCache) open(ctx context.Context, e *sourceEntry, acquire func(ctx context.Context) (Original, error)) {
	defer c.m.wg.Done()
	if e.cancel != nil {
		defer e.cancel()
	}
	orig, err := acquire(ctx)
	var img *imaging.Image
	if err == nil {
		if ctx.Err() != nil {
			err = ctx.Err()
		} else if orig.Proxy {
			img, err = c.m.core.OpenProxy(orig.Path, nil)
		} else if orig.Path != "" {
			img, err = c.m.core.OpenPath(orig.Path)
		} else {
			img, err = c.m.core.OpenSynthetic(orig.SyntheticWidth, orig.SyntheticHeight)
		}
		if err != nil {
			orig.release()
		}
	}
	var defaults []byte
	var wb *wbPair
	var pk *imaging.ProxyKey
	if err == nil && orig.Proxy {
		var k imaging.ProxyKey
		if k, err = img.ProxyKey(); err == nil {
			pk = &k
		} else {
			img.Close()
			orig.release()
			img = nil
		}
	}
	if err == nil {
		if ctx.Err() != nil {
			err = ctx.Err()
		} else {
			defaults, err = img.DefaultParams()
		}
		if err == nil {
			wb = readWBAsShot(img)
		} else {
			img.Close()
			orig.release()
			img = nil
		}
	}
	c.mu.Lock()
	e.err, e.orig, e.img, e.defaults, e.wbAsShot, e.proxy = err, orig, img, defaults, wb, pk
	if img != nil {
		e.info = img.Info()
	}
	orphan := err == nil && e.refs == 0
	if (err != nil || orphan) && c.entries[e.key] == e {
		delete(c.entries, e.key) // a failed open is retried by the next get
	}
	if !orphan {
		close(e.done)
	}
	c.mu.Unlock()
	if orphan {
		img.Close()
		orig.release()
		close(e.done)
	}
}

// peek returns a referenced entry for key when one exists, nil otherwise.
func (c *sourceCache) peek(key string) *sourceEntry {
	c.mu.Lock()
	defer c.mu.Unlock()
	e := c.entries[key]
	if e != nil {
		e.refs++
	}
	return e
}

// imageDefaults returns the full image-default params of an asset that is not open in a
// session: Options.ImageDefaults when set, otherwise fileDefaults. It may open a file, so it
// is not to be called inside a catalog transaction.
func (m *Module) imageDefaults(ctx context.Context, a *catalog.Asset) ([]byte, error) {
	if m.opts.ImageDefaults != nil {
		return m.opts.ImageDefaults(ctx, a.ID)
	}
	return m.fileDefaults(ctx, a), nil
}

// fileDefaults asks the core for the image defaults of an asset's original
// (okp_params_default: generic defaults with camera crop and Q2 preview settings). An
// original a session already has open is shared; otherwise it is opened for the question when
// it is at hand without a fetch (LocalSource: the inbox copy or the SSD cache), under a key of
// its own, so that an original that is not at hand never becomes a session's failed open. An
// original that would have to be fetched from a root, or that cannot be opened, gets the
// generic defaults: a paste is not worth reading hundreds of originals off a disk for, and a
// file the core cannot open has no camera crop to lose.
func (m *Module) fileDefaults(ctx context.Context, a *catalog.Asset) []byte {
	if a.DevelopReason != "" {
		return imaging.DefaultParams()
	}
	key := m.opts.Source.Key(a)
	src := m.sources.peek(key)
	if src != nil && !src.isDone() {
		// A session is fetching it right now: do not wait for a root.
		m.sources.release(src)
		src = nil
	} else if src == nil {
		ls, ok := m.opts.Source.(LocalSource)
		if !ok {
			return imaging.DefaultParams()
		}
		asset := *a
		src = m.sources.get("defaults:"+key, func(ctx context.Context) (Original, error) {
			return ls.AcquireLocal(ctx, &asset)
		})
	}
	if src == nil {
		return imaging.DefaultParams()
	}
	defer m.sources.release(src)
	if err := src.wait(ctx); err != nil || src.defaults == nil {
		return imaging.DefaultParams()
	}
	return src.defaults
}

func readWBAsShot(img *imaging.Image) *wbPair {
	meta, err := img.Meta()
	if err != nil {
		return nil
	}
	return parseWBAsShot(meta)
}

func parseWBAsShot(meta []byte) *wbPair {
	var m struct {
		WB *wbPair `json:"wb_as_shot"`
	}
	if json.Unmarshal(meta, &m) != nil || m.WB == nil || m.WB.Temp == "" || m.WB.Tint == "" {
		return nil
	}
	return m.WB
}

func (c *sourceCache) retain(e *sourceEntry) {
	c.mu.Lock()
	e.refs++
	c.mu.Unlock()
}

// retainLive adds a reference to an open entry that is still referenced, and reports false
// for one that failed or was already released.
func (c *sourceCache) retainLive(e *sourceEntry) bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	if e.refs <= 0 || !e.isDone() || e.err != nil {
		return false
	}
	e.refs++
	return true
}

func (c *sourceCache) release(e *sourceEntry) {
	c.mu.Lock()
	e.refs--
	abandoned := e.refs == 0 && e.cancel != nil && !e.isDone()
	if abandoned {
		// Do not let a new selection join a canceled download. GetOrFetch
		// serializes any retry against the old transfer while it unwinds.
		if c.entries[e.key] == e {
			delete(c.entries, e.key)
		}
		e.cancel()
	}
	free := e.refs == 0 && e.isDone() && e.err == nil
	if free && c.entries[e.key] == e {
		delete(c.entries, e.key)
	}
	c.mu.Unlock()
	if abandoned {
		<-e.done
	} // wait for the canceled acquire and cleanup to unwind before freeing caller slots
	if free {
		e.img.Close()
		e.orig.release()
	}
}

func (c *sourceCache) count() int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return len(c.entries)
}

// ---- base cache ---------------------------------------------------------------------------

type baseKey struct {
	src   string
	scale int
	lens  uint32
}

// baseEntry is one base image in the cache. refs counts sessions (their preview base) and
// requests using it; only an entry with no references can be evicted.
type baseEntry struct {
	key   baseKey
	src   *sourceEntry
	bytes int64
	done  chan struct{}

	// guarded by baseCache.mu
	refs       int
	last       time.Time
	hint       bool               // not yet used by a foreground caller
	cancel     context.CancelFunc // non-nil during a speculative build
	retiring   bool               // interrupted; new callers wait for cleanup and retry
	checkProxy bool               // a prediction deferred checking/replacing the SSD proxy until selection
	writing    bool               // a delayed proxy writer already holds a reference
	gone       bool               // removed from the cache; freed when refs reaches 0

	// set before done is closed
	base *imaging.Base
	err  error
}

var errCacheFull = errors.New("develop: the base cache is full")

type baseCache struct {
	m   *Module
	cap int64

	mu           sync.Mutex
	buildingHint *baseEntry // at most one, preemptible until promoted
	used         int64      // bytes of every entry in the map, building ones included
	peak         int64
	entries      map[baseKey]*baseEntry
	freed        chan struct{} // closed (and replaced) whenever bytes are released or become evictable
}

func newBaseCache(m *Module, capBytes int64) *baseCache {
	return &baseCache{m: m, cap: capBytes, entries: map[baseKey]*baseEntry{}, freed: make(chan struct{})}
}

// roomChanged returns a channel that is closed the next time bytes are released or a base
// becomes unused, for callers waiting until something fits.
func (c *baseCache) roomChanged() <-chan struct{} {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.freed
}

func (c *baseCache) signalLocked() {
	close(c.freed)
	c.freed = make(chan struct{})
}

// get returns a referenced, built base of src at scale with the lens flags, building it if
// needed (one build per key however many wait). errCacheFull when it cannot be admitted under
// the byte cap even after evicting every unused base. src must be open.
func (c *baseCache) get(ctx context.Context, src *sourceEntry, scale int, lens uint32) (*baseEntry, error) {
	return c.getShared(ctx, src, scale, lens, time.Time{})
}

// A nonzero batch is a hint. Hints never displace a foreground base, queue
// for a worker or take space from an earlier prediction in the same batch.
func (c *baseCache) getShared(ctx context.Context, src *sourceEntry, scale int, lens uint32, batch time.Time) (*baseEntry, error) {
	key := baseKey{src.key, scale, lens}
	hint := !batch.IsZero()
retry:
	if ctx.Err() != nil {
		return nil, context.Cause(ctx)
	}
	c.mu.Lock()
	e := c.entries[key]
	var victims []*baseEntry
	if e != nil {
		if e.retiring {
			c.mu.Unlock()
			select {
			case <-e.done:
				goto retry
			case <-ctx.Done():
				return nil, context.Cause(ctx)
			}
		}
		if !hint {
			e.hint = false
		}
		e.refs++
	} else {
		if c.m.ctx.Err() != nil || !c.m.sources.retainLive(src) {
			c.mu.Unlock()
			return nil, errModuleClosed
		}
		need := src.img.BaseBytesFor(scale, lens)
		if hint && !c.m.pool.tryAcquire() {
			c.mu.Unlock()
			c.m.sources.release(src)
			return nil, errCacheFull
		}
		var ok bool
		if victims, ok = c.makeRoomLocked(need, batch); !ok {
			var wait *baseEntry
			if hint {
				c.m.pool.release()
			} else {
				wait = c.interruptLocked()
			}
			c.mu.Unlock()
			c.m.sources.release(src)
			if wait != nil {
				select {
				case <-wait.done:
					goto retry
				case <-ctx.Done():
					return nil, context.Cause(ctx)
				}
			}
			return nil, errCacheFull
		}
		e = &baseEntry{key: key, src: src, bytes: need, done: make(chan struct{}), refs: 1, last: time.Now(), hint: hint}
		c.entries[key] = e
		c.used += need
		c.peak = max(c.peak, c.used)
		buildCtx := c.m.ctx
		if hint {
			buildCtx, e.cancel = context.WithCancel(buildCtx)
			c.buildingHint = e
		}
		c.m.wg.Add(1)
		go c.build(buildCtx, e)
	}
	c.mu.Unlock()
	c.free(victims)
	select {
	case <-e.done:
	case <-ctx.Done():
		c.release(e)
		if hint && e.cancel != nil {
			<-e.done
		}
		return nil, context.Cause(ctx)
	}
	if e.err != nil {
		c.release(e)
		return nil, e.err
	}
	return e, nil
}

func (c *baseCache) yieldPrefetch() {
	c.mu.Lock()
	c.interruptLocked()
	c.mu.Unlock()
}

func (c *baseCache) interruptLocked() *baseEntry {
	e := c.buildingHint
	if e == nil || !e.hint {
		return nil
	}
	e.retiring = true
	e.cancel()
	return e
}

// makeRoomLocked evicts unused bases, least recently used first, until need more bytes fit
// under the cap. It evicts nothing and reports false when that is impossible.
func (c *baseCache) makeRoomLocked(need int64, batch time.Time) ([]*baseEntry, bool) {
	hint := !batch.IsZero()
	if !hint && c.used+need <= c.cap {
		return nil, true
	}
	var idle []*baseEntry
	var idleBytes int64
	var hints int
	for _, e := range c.entries {
		if hint {
			if !e.hint {
				continue
			}
			hints++
			if !e.last.Before(batch) {
				continue
			}
		}
		if e.refs == 0 && e.base != nil {
			idle = append(idle, e)
			idleBytes += e.bytes
		}
	}
	if c.used-idleBytes+need > c.cap || hints-len(idle) >= maxPrefetch {
		return nil, false
	}
	sort.Slice(idle, func(i, j int) bool {
		if idle[i].hint != idle[j].hint {
			return idle[i].hint
		}
		return idle[i].last.Before(idle[j].last)
	})
	var victims []*baseEntry
	for _, e := range idle {
		if c.used+need <= c.cap && hints-len(victims) < maxPrefetch {
			break
		}
		c.removeLocked(e)
		victims = append(victims, e)
	}
	return victims, true
}

func (c *baseCache) removeLocked(e *baseEntry) {
	if e.gone {
		return
	}
	e.gone = true
	delete(c.entries, e.key)
	c.used -= e.bytes
	c.signalLocked()
}

// free releases removed entries that nobody references.
func (c *baseCache) free(es []*baseEntry) {
	for _, e := range es {
		if e.base != nil {
			e.base.Close()
		}
		c.m.sources.release(e.src)
	}
}

func (c *baseCache) build(ctx context.Context, e *baseEntry) {
	defer c.m.wg.Done()
	var base *imaging.Base
	var err error
	if e.cancel != nil {
		defer e.cancel()
	} else {
		err = c.m.pool.acquire(ctx)
	}
	if err == nil {
		base, err = e.src.img.Build(ctx, e.key.scale, e.key.lens)
		c.m.pool.release()
	}
	proxy := err == nil && c.m.wantsProxy(e.src, e.key.scale)
	c.mu.Lock()
	if c.buildingHint == e {
		c.buildingHint = nil
	}
	if e.retiring {
		err = context.Canceled
	}
	e.checkProxy = proxy && e.hint && !e.retiring
	proxy = proxy && !e.hint
	e.base, e.err = base, err
	var orphan []*baseEntry
	if err != nil {
		c.removeLocked(e)
		// Waiters release their references; the source reference of the entry goes now.
		orphan = append(orphan, &baseEntry{src: e.src, base: base})
		e.base = nil
	} else if e.gone && e.refs == 0 {
		orphan = append(orphan, e)
		proxy = false
	}
	if proxy {
		e.writing = true
		e.refs++ // the proxy writer's, released when it is done (WP-E3)
	}
	close(e.done)
	c.mu.Unlock()
	c.free(orphan)
	if proxy {
		c.m.writeProxyLater(e)
	}
}

// retain adds a reference to an entry the caller already holds one on.
func (c *baseCache) retain(e *baseEntry) {
	c.mu.Lock()
	e.refs++
	c.mu.Unlock()
}

func (c *baseCache) release(e *baseEntry) {
	c.mu.Lock()
	e.refs--
	e.last = time.Now()
	free := e.gone && e.refs == 0 && e.base != nil
	if e.refs == 0 {
		if c.buildingHint == e {
			c.interruptLocked()
		}
		c.signalLocked()
	}
	c.mu.Unlock()
	if free {
		c.free([]*baseEntry{e})
	}
}

// evictIdle drops unused bases not used since BaseIdle.
func (c *baseCache) evictIdle(now time.Time) {
	c.mu.Lock()
	var victims []*baseEntry
	for _, e := range c.entries {
		if e.refs == 0 && e.base != nil && now.Sub(e.last) >= c.m.opts.BaseIdle {
			c.removeLocked(e)
			victims = append(victims, e)
		}
	}
	c.mu.Unlock()
	c.free(victims)
}

// closeAll removes every entry; those still referenced are freed by their last release.
// Builds have finished (the module waited for them).
func (c *baseCache) closeAll() {
	c.mu.Lock()
	var victims []*baseEntry
	for _, e := range c.entries {
		c.removeLocked(e)
		if e.refs == 0 && e.base != nil {
			victims = append(victims, e)
		}
	}
	c.mu.Unlock()
	c.free(victims)
}

func (c *baseCache) stats() (n int, used, peak int64) {
	c.mu.Lock()
	defer c.mu.Unlock()
	return len(c.entries), c.used, c.peak
}
