package develop

// Proxies (WP-E3, docs/PIPELINE.md 20, STORAGE.md 4): the preview base of a photo kept on the
// SSD as CACHE/proxies/ab/cd/<sha>.okpx, so that Develop opens it again without the original:
// instantly, and when the original is not on the SSD and its root is offline.
//
//   - Lookup (session.warm): the asset's proxy is opened through the source cache under the key
//     "proxy:<sha>" (okp_open_proxy checks the whole file). It is used when its key matches
//     what the session would build: the preview scale of its size, and the lens flags of the
//     edit masked with the file's lens data (18.5). The cache pins it while it is open.
//   - Writing: every base built from an original at its preview scale is written as the
//     asset's proxy, in the background, after ProxyWriteDelay, one at a time, replacing a
//     proxy with another key (a lens switch changed). The write reads the base without taking
//     its render slot, never delays a frame, ends with the module, and a failure is logged.
//     There is one proxy per asset: the one of the latest preview base built.
//   - A session opened from a proxy has its original opened on demand (s.original): for a
//     finer base than the proxy's, or other lens flags. When the original cannot be had
//     because its root is offline, a render that wants a finer base gets the proxy's (except
//     a 1:1 view, scale 1), and everything that needs other lens flags or scale 1 answers
//     503 root_offline.

import (
	"context"
	"encoding/hex"
	"errors"
	"strings"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/server/events"
)

// proxySHA is the content hash a proxy of src is keyed by, or "" when src cannot have one
// (the synthetic chart, an image opened from a proxy).
func (m *Module) proxySHA(src *sourceEntry) string {
	if m.opts.Proxies == nil || src.proxy != nil || src.img == nil || src.info.Synthetic() {
		return ""
	}
	if sha, ok := strings.CutPrefix(src.key, "sha:"); ok && len(sha) == 64 {
		return sha
	}
	return ""
}

// wantsProxy reports whether a base of src at scale is the one to keep as its proxy.
func (m *Module) wantsProxy(src *sourceEntry, scale int) bool {
	return m.proxySHA(src) != "" && m.opts.Proxies.Cap(cache.Proxies) != 0 && scale >= 2 && scale == m.firstPreviewScale(src)
}

// firstPreviewScale is the scale previewBase tries first for src.
func (m *Module) firstPreviewScale(src *sourceEntry) int {
	first := previewScale(src.info, m.opts.PreviewEdge)
	for first < 8 && src.img.BaseBytes(first) > m.opts.BaseCacheBytes/int64(m.opts.MaxSessions) {
		first *= 2
	}
	return first
}

// ensureProxy writes the proxy of the preview base e when the asset has none (a proxy that
// was evicted or found damaged while its base stayed cached).
func (m *Module) ensureProxy(e *baseEntry) {
	sha := m.proxySHA(e.src)
	if sha == "" || !m.wantsProxy(e.src, e.key.scale) {
		return
	}
	present := m.opts.Proxies.Contains(cache.Proxies, cache.Key{SHA: sha})
	m.bases.mu.Lock()
	if e.gone || e.writing || (present && !e.checkProxy) {
		m.bases.mu.Unlock()
		return
	}
	e.checkProxy = false
	e.writing = true
	e.refs++
	m.bases.mu.Unlock()
	m.writeProxyLater(e)
}

// writeProxyLater writes the proxy of the base e (referenced for the writer) in the
// background. Called by the base cache under the module's wait group.
func (m *Module) writeProxyLater(e *baseEntry) {
	m.wg.Add(1)
	go func() {
		defer m.wg.Done()
		defer m.bases.release(e)
		defer func() { m.bases.mu.Lock(); e.writing = false; m.bases.mu.Unlock() }()
		select {
		case <-time.After(m.opts.ProxyWriteDelay):
		case <-m.ctx.Done():
			return
		}
		select {
		case m.proxySlot <- struct{}{}:
		case <-m.ctx.Done():
			return
		}
		defer func() { <-m.proxySlot }()
		if err := m.writeProxy(m.ctx, e); err != nil && m.ctx.Err() == nil {
			m.opts.Logf("develop: proxy of %s (scale %d): %v", e.src.key, e.key.scale, err)
		}
	}()
}

// writeProxy writes the asset's proxy from e unless one with the same key is there already.
func (m *Module) writeProxy(ctx context.Context, e *baseEntry) error {
	sha := m.proxySHA(e.src)
	var sum [32]byte
	if _, err := hex.Decode(sum[:], []byte(sha)); err != nil {
		return err
	}
	want := imaging.ProxyKey{SHA256: sum, Scale: e.key.scale, Lens: e.key.lens & (e.src.info.LensMask() | imaging.CameraJPEG)}
	key := cache.Key{SHA: sha}
	if h, err := m.opts.Proxies.Get(cache.Proxies, key); err == nil {
		img, err := m.core.OpenProxy(h.Path(), &want)
		h.Release()
		if err == nil {
			img.Close()
			return nil // the same proxy is there
		}
	}
	w, err := m.opts.Proxies.Create(cache.Proxies, key)
	if err != nil {
		return err
	}
	t0 := time.Now()
	if err := e.base.WriteProxy(ctx, sum, w); err != nil {
		w.Abort()
		return err
	}
	if err := ctx.Err(); err != nil {
		w.Abort()
		return err
	}
	ent, err := w.Commit()
	if err == nil && m.opts.OnProxy != nil {
		m.opts.OnProxy(ProxyEvent{SHA: sha, Scale: e.key.scale, Lens: want.Lens, Bytes: ent.Bytes, Took: time.Since(t0)})
	}
	return err
}

// ProxyEvent reports a proxy written (Options.OnProxy): for tests and measurements.
type ProxyEvent struct {
	SHA   string
	Scale int
	Lens  uint32
	Bytes int64
	Took  time.Duration
}

// openProxy opens the asset's proxy as a referenced source entry when it holds the preview
// base the session needs (lens: the edit's flags, unmasked), or returns nil. A proxy that does
// not open (damaged, another core version) is removed from the cache.
func (m *Module) openProxy(ctx context.Context, a *catalog.Asset, lens uint32, useDefaults, hint bool) *sourceEntry {
	if m.opts.Proxies == nil || a.DevelopReason != "" {
		return nil
	}
	if _, synthetic := m.opts.Source.(SyntheticSource); synthetic {
		return nil
	}
	sha := a.SHA()
	if len(sha) != 64 {
		return nil
	}
	key := cache.Key{SHA: sha}
	if !m.opts.Proxies.Contains(cache.Proxies, key) {
		return nil
	}
	src := m.sources.getShared("proxy:"+sha, func(context.Context) (Original, error) {
		h, err := m.opts.Proxies.Get(cache.Proxies, key)
		if err != nil {
			return Original{}, err
		}
		return Original{Path: h.Path(), Proxy: true, Release: h.Release}, nil
	}, hint)
	if err := src.wait(ctx); err != nil {
		m.sources.release(src)
		if !hint && !errors.Is(err, cache.ErrNotFound) && ctx.Err() == nil {
			m.opts.Logf("develop: proxy of asset %d is not usable, removing it: %v", a.ID, err)
			_ = m.opts.Proxies.Remove(cache.Proxies, key)
		}
		return nil
	}
	// A clean photo can default to JPEG even when its last saved proxy was RAW.
	if useDefaults {
		flags, err := imaging.LensFlags(src.defaults)
		if err != nil {
			m.sources.release(src)
			return nil
		}
		lens = flags
	}
	k := src.proxy
	if hex.EncodeToString(k.SHA256[:]) != sha || k.Scale != m.firstPreviewScale(src) ||
		!proxyLensOK(src, lens) {
		m.sources.release(src)
		return nil
	}
	return src
}

// proxyLensOK reports whether the proxy source src holds the base for lens (unmasked).
func proxyLensOK(src *sourceEntry, lens uint32) bool {
	return src.proxy != nil && src.proxy.Lens == lens&(src.info.LensMask()|imaging.CameraJPEG)
}

// original returns a referenced entry of the session's original, opening it (and fetching it
// from its root) when the session was opened from a proxy. The session keeps its own
// reference once it is open, so later calls are immediate. Release the result.
func (s *session) original(ctx context.Context) (*sourceEntry, error) {
	m := s.m
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return nil, errSessionGone
	}
	if s.src != nil && s.src.proxy == nil {
		m.sources.retain(s.src)
		src := s.src
		s.mu.Unlock()
		return src, nil
	}
	if s.full != nil {
		m.sources.retain(s.full)
		full := s.full
		s.mu.Unlock()
		return full, nil
	}
	s.mu.Unlock()
	a := s.asset
	src := m.sources.get(m.opts.Source.Key(&a), func(ctx context.Context) (Original, error) {
		return m.opts.Source.Acquire(ctx, &a)
	})
	if err := src.wait(ctx); err != nil {
		m.sources.release(src)
		var ro *RootOfflineError
		if errors.As(err, &ro) {
			s.setFullRes(false)
		}
		return nil, err
	}
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		m.sources.release(src)
		return nil, errSessionGone
	}
	if s.full == nil {
		m.sources.retain(src) // the session's
		s.full = src
	}
	s.mu.Unlock()
	s.setFullRes(true)
	return src, nil
}

// setFullRes records whether the original is at hand and tells the client when it changes.
func (s *session) setFullRes(v bool) {
	s.mu.Lock()
	publish := !s.closed && s.fullRes != v && s.state == stateReady
	if !s.closed {
		s.fullRes = v
	}
	s.mu.Unlock()
	if publish {
		s.m.pub.Publish(events.Develop(s.id, stateReady, nil, v))
	}
}

// pollFullRes rechecks, for the sessions opened from a proxy without their original, whether
// the original became available (its root came online, it was cached), and tells the client.
func (m *Module) pollFullRes() {
	as, ok := m.opts.Source.(AvailableSource)
	if !ok {
		return
	}
	m.mu.Lock()
	var check []*session
	for _, s := range m.sessions {
		s.mu.Lock()
		if !s.closed && s.state == stateReady && s.src != nil && s.src.proxy != nil && s.full == nil {
			check = append(check, s)
		}
		s.mu.Unlock()
	}
	m.mu.Unlock()
	for _, s := range check {
		s.setFullRes(as.Available(&s.asset))
	}
}

// initialFullRes must not probe a remote volume on the critical path to
// an SSD proxy. The normal full_res poll publishes remote availability;
// an earlier zoom can still acquire the original directly.
func (m *Module) initialFullRes(a *catalog.Asset) bool {
	switch src := m.opts.Source.(type) {
	case CacheSource:
		return src.local(a)
	case *CacheSource:
		return src.local(a)
	case AvailableSource:
		return src.Available(a)
	default:
		return true
	}
}
