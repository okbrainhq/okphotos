package develop

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"sync"
	"sync/atomic"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/server/events"
)

// Base states of a session (API.md 6.2).
const (
	stateFetching = "fetching"
	stateDecoding = "decoding"
	stateReady    = "ready"
	stateFailed   = "failed"
)

var (
	errSuperseded  = errors.New("develop: superseded by a newer request")
	errSessionGone = errors.New("develop: the session was closed")
)

// session is one photo open in Develop.
type session struct {
	id    string
	m     *Module
	asset catalog.Asset // as it was at open

	ctx    context.Context // ends with errSessionGone when the session closes
	cancel context.CancelCauseFunc
	last   atomic.Int64 // unix nanoseconds of the last call

	opened     chan struct{} // closed when the original is open (or failed)
	ready      chan struct{} // closed when the preview base is ready (or failed)
	openedOnce sync.Once
	readyOnce  sync.Once

	mu      sync.Mutex
	state   string
	err     error // the failure when state is failed
	closed  bool
	src     *sourceEntry // referenced while the session lives (pins the original, or the proxy)
	preview *baseEntry   // referenced while the session lives
	full    *sourceEntry // the original, once opened, of a session opened from a proxy (WP-E3)
	fullRes bool         // capabilities.full_res: the original is open or could be had

	render latest
	hist   latest
}

func (s *session) touch() { s.last.Store(time.Now().UnixNano()) }

func newSessionID() string {
	var b [8]byte
	_, _ = rand.Read(b[:])
	return "s_" + hex.EncodeToString(b[:])
}

// openSession returns the asset's session, creating it (and starting to warm its preview base)
// when there is none. Opening a fifth session closes the least recently used one.
func (m *Module) openSession(a catalog.Asset, params []byte) (*session, error) {
	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		return nil, errModuleClosed
	}
	var failed *session
	if s := m.byAsset[a.ID]; s != nil {
		if st, _, _, _ := s.snapshot(); st != stateFailed {
			s.touch()
			m.mu.Unlock()
			return s, nil
		}
		// Opening again retries a failed session (the original may be reachable now).
		m.dropLocked(s)
		failed = s
	}
	s := &session{id: newSessionID(), m: m, asset: a, state: stateFetching, fullRes: true,
		opened: make(chan struct{}), ready: make(chan struct{})}
	s.ctx, s.cancel = context.WithCancelCause(m.ctx)
	s.touch()
	m.sessions[s.id] = s
	m.byAsset[a.ID] = s
	var evict []*session
	for len(m.sessions) > m.opts.MaxSessions {
		lru := s
		for _, o := range m.sessions {
			if o != s && (lru == s || o.last.Load() < lru.last.Load()) {
				lru = o
			}
		}
		m.dropLocked(lru)
		evict = append(evict, lru)
	}
	m.wg.Add(1)
	m.mu.Unlock()
	if failed != nil {
		evict = append(evict, failed)
	}
	for _, o := range evict {
		o.shut()
	}
	m.pub.Publish(events.Develop(s.id, stateFetching, nil, true))
	go s.warm(params)
	return s, nil
}

// warm opens the original and builds the preview base, publishing each state change.
func (s *session) warm(params []byte) {
	defer s.m.wg.Done()
	m := s.m
	a := s.asset
	lens := previewLens(params)
	// A delayed proxy write can finish after the original preview was built.
	// Prefer the exact in-memory base to reopening and verifying the whole proxy.
	if src := m.sources.peek(m.opts.Source.Key(&a)); src != nil {
		if src.isDone() && src.err == nil {
			flags := lens
			if params == nil {
				flags = previewLens(src.defaults)
			}
			if be := m.cachedPreview(src, flags); be != nil {
				defer m.sources.release(src)
				if !s.adoptSource(src) {
					m.bases.release(be)
					s.markOpened()
					s.markReady()
					return
				}
				s.finishWarm(be, true)
				return
			}
		}
		m.sources.release(src)
	}
	// A proxy of the preview base (WP-E3): ready without the original.
	if src := m.openProxy(s.ctx, &a, lens, params == nil, false); src != nil {
		defer m.sources.release(src)
		if s.warmFromProxy(src, src.proxy.Lens) {
			return
		}
	}
	// warm holds its own reference while it works; the session holds another until it closes.
	src := m.sources.get(m.opts.Source.Key(&a), func(ctx context.Context) (Original, error) {
		return m.opts.Source.Acquire(ctx, &a)
	})
	defer m.sources.release(src)
	if !s.adoptSource(src) {
		s.markOpened()
		s.markReady()
		return
	}
	// The source may be shared with another session and open already; fetching ends here.
	if err := src.wait(s.ctx); err != nil {
		s.fail(err)
		return
	}
	s.setState(stateDecoding, nil)
	s.markOpened()

	if params == nil {
		lens = previewLens(src.defaults)
	}
	be, err := m.previewBase(s.ctx, src, lens)
	if err != nil {
		s.fail(err)
		return
	}
	s.finishWarm(be, true)
}

// cachedPreview takes a foreground reference only on an exact, ready hit.
func (m *Module) cachedPreview(src *sourceEntry, lens uint32) *baseEntry {
	key := baseKey{src.key, m.firstPreviewScale(src), lens}
	m.bases.mu.Lock()
	defer m.bases.mu.Unlock()
	if e := m.bases.entries[key]; e != nil && e.base != nil {
		e.hint = false
		e.refs++
		return e
	}
	return nil
}

func (s *session) finishWarm(be *baseEntry, full bool) {
	m := s.m
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		m.bases.release(be)
		s.markOpened()
		s.markReady()
		return
	}
	s.preview = be
	s.state = stateReady
	s.fullRes = full
	s.mu.Unlock()
	s.markOpened()
	s.markReady()
	m.pub.Publish(events.Develop(s.id, stateReady, nil, full))
	// An unused prediction did not schedule a proxy write. Only do it once
	// selected, with a live reference even if the session closes immediately.
	if be.src.proxy == nil {
		m.ensureProxy(be)
	}
}

// warmFromProxy makes the session ready from the proxy src (referenced by the caller). It
// reports false when the proxy's base cannot be had; the caller then opens the original.
func (s *session) warmFromProxy(src *sourceEntry, lens uint32) bool {
	m := s.m
	if !s.adoptSource(src) {
		s.markOpened()
		s.markReady()
		return true
	}
	// full_res is known before the base: open answers once the source is open (markOpened).
	full := m.initialFullRes(&s.asset)
	if be := m.cachedPreview(src, lens); be != nil {
		s.finishWarm(be, full)
		return true
	}
	s.mu.Lock()
	s.fullRes = full
	s.mu.Unlock()
	s.setState(stateDecoding, nil)
	s.markOpened()
	be, err := m.previewBase(s.ctx, src, lens)
	if err != nil {
		if errors.Is(err, errSessionGone) || errors.Is(err, errModuleClosed) || s.ctx.Err() != nil {
			s.fail(err)
			return true
		}
		m.opts.Logf("develop: session %s (asset %d): proxy base: %v", s.id, s.asset.ID, err)
		s.mu.Lock()
		if s.src == src {
			s.src = nil
			m.sources.release(src) // the session's reference, unless shut already took it
		}
		s.fullRes = true
		s.mu.Unlock()
		return false
	}
	s.finishWarm(be, full)
	return true
}

func (s *session) markOpened() { s.openedOnce.Do(func() { close(s.opened) }) }
func (s *session) markReady()  { s.readyOnce.Do(func() { close(s.ready) }) }

// previewBase gets the preview base: at the preview scale, or coarser when that is larger than
// a session's share of the base cache (BaseCacheBytes / MaxSessions, so the previews of all
// sessions always fit together) or does not fit now. When not even scale 8 fits (every byte is
// in use by other sessions and renders) it waits for room: sessions close and renders end, and
// a render waiting for this session gives up after ReadyTimeout with not_ready.
func (m *Module) previewBase(ctx context.Context, src *sourceEntry, lens uint32) (*baseEntry, error) {
	first, last := m.firstPreviewScale(src), 8
	if src.proxy != nil {
		first, last = src.proxy.Scale, src.proxy.Scale // the one base a proxy holds
	}
	for {
		changed := m.bases.roomChanged()
		for scale := first; scale <= last; scale *= 2 {
			be, err := m.bases.get(ctx, src, scale, lens)
			if !errors.Is(err, errCacheFull) {
				return be, err
			}
		}
		select {
		case <-changed:
		case <-time.After(time.Second):
		case <-ctx.Done():
			return nil, context.Cause(ctx)
		}
	}
}

func (s *session) adoptSource(src *sourceEntry) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return false
	}
	s.m.sources.retain(src)
	s.src = src
	return true
}

func (s *session) setState(state string, errText *string) {
	s.mu.Lock()
	if s.closed || s.state == state {
		s.mu.Unlock()
		return
	}
	s.state = state
	full := s.fullRes
	s.mu.Unlock()
	s.m.pub.Publish(events.Develop(s.id, state, errText, full))
}

func (s *session) fail(err error) {
	s.mu.Lock()
	closed := s.closed
	if !closed {
		s.state, s.err = stateFailed, err
	}
	s.mu.Unlock()
	s.markOpened()
	s.markReady()
	if closed {
		return
	}
	if !errors.Is(err, errSessionGone) && !errors.Is(err, errModuleClosed) {
		s.m.opts.Logf("develop: session %s (asset %d): %v", s.id, s.asset.ID, err)
	}
	msg := failureText(err)
	s.m.pub.Publish(events.Develop(s.id, stateFailed, &msg, false))
}

// snapshot returns the state and, when open, the source.
func (s *session) snapshot() (state string, err error, src *sourceEntry, preview *baseEntry) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.state, s.err, s.src, s.preview
}

// session returns an open session and marks it used, or nil.
func (m *Module) session(id string) *session {
	m.mu.Lock()
	defer m.mu.Unlock()
	s := m.sessions[id]
	if s != nil {
		s.touch()
	}
	return s
}

func (m *Module) dropLocked(s *session) {
	delete(m.sessions, s.id)
	if m.byAsset[s.asset.ID] == s {
		delete(m.byAsset, s.asset.ID)
	}
}

// closeSession ends a session: its requests get session_gone and its source and preview base
// are released (the base stays cached until evicted).
func (m *Module) closeSession(s *session) {
	m.mu.Lock()
	m.dropLocked(s)
	m.mu.Unlock()
	s.shut()
}

func (s *session) shut() {
	s.cancel(errSessionGone)
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return
	}
	s.closed = true
	src, prev, full := s.src, s.preview, s.full
	s.src, s.preview, s.full = nil, nil, nil
	s.mu.Unlock()
	if prev != nil {
		s.m.bases.release(prev)
	}
	if full != nil {
		s.m.sources.release(full)
	}
	if src != nil {
		s.m.sources.release(src)
	}
}

func (m *Module) closeIdleSessions(now time.Time) {
	m.mu.Lock()
	var idle []*session
	for _, s := range m.sessions {
		if now.Sub(time.Unix(0, s.last.Load())) >= m.opts.SessionIdle {
			m.dropLocked(s)
			idle = append(idle, s)
		}
	}
	m.mu.Unlock()
	for _, s := range idle {
		s.shut()
	}
}

// previewScale is the coarsest scale whose base still has a long edge of at least edge pixels
// (scale 4 for a 47 MP photo and edge 2048: 2092 x 1396).
func previewScale(info imaging.ImageInfo, edge int) int {
	long := max(info.Width, info.Height)
	for _, s := range []int{8, 4, 2} {
		if long/s >= edge {
			return s
		}
	}
	return 1
}

// ---- latest wins --------------------------------------------------------------------------

// latest implements "latest wins" for one counter of a session (API.md 6.3): it remembers
// the highest seq seen and cancels the request in flight when a newer one arrives.
type latest struct {
	mu      sync.Mutex
	seen    bool
	highest int64
	cur     *flight
}

type flight struct {
	cancel context.CancelCauseFunc
}

// begin registers request seq. It returns nil when a higher seq was already seen; otherwise a
// context that ends with errSuperseded when a newer request arrives (and with errSessionGone
// when the session closes), and the function to call when the request is done.
func (l *latest) begin(parent context.Context, s *session, seq int64) (context.Context, func()) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.seen && seq < l.highest {
		return nil, nil
	}
	l.seen, l.highest = true, seq
	if l.cur != nil {
		l.cur.cancel(errSuperseded)
	}
	ctx, cancel := context.WithCancelCause(parent)
	stop := context.AfterFunc(s.ctx, func() { cancel(errSessionGone) })
	f := &flight{cancel: cancel}
	l.cur = f
	return ctx, func() {
		stop()
		cancel(context.Canceled)
		l.mu.Lock()
		if l.cur == f {
			l.cur = nil
		}
		l.mu.Unlock()
	}
}
