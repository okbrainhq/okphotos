package develop

import (
	"context"
	"net/http"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/server"
)

const maxPrefetch = 3

func (m *Module) handlePrefetch(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		IDs []int64 `json:"asset_ids"`
	}
	if herr := decode(r, &req); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if len(req.IDs) == 0 || len(req.IDs) > maxPrefetch {
		server.WriteError(w, server.BadRequest("asset_ids", "expected one to three asset IDs"))
		return
	}
	seen := make(map[int64]bool)
	for _, id := range req.IDs {
		if id <= 0 || seen[id] {
			server.WriteError(w, server.BadRequest("asset_ids", "IDs must be distinct and positive"))
			return
		}
		seen[id] = true
	}
	// The normal module Close hook runs *after* HTTP drains. Interrupt long
	// transfers at the start of graceful shutdown as well.
	if srv, ok := r.Context().Value(http.ServerContextKey).(*http.Server); ok {
		m.shutdownOnce.Do(func() { srv.RegisterOnShutdown(m.stopPrefetch) })
	}
	m.prefetch(r.Context(), req.IDs)
	w.WriteHeader(http.StatusNoContent)
}

// Serialize predictions across tabs, with room for one replacement batch
// while a canceled transfer winds down. Never grow a backlog on rapid scroll.
func (m *Module) prefetch(parent context.Context, ids []int64) {
	select {
	case m.prefetchQueue <- struct{}{}:
		defer func() { <-m.prefetchQueue }()
	default:
		return
	}
	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		return
	}
	m.wg.Add(1)
	m.mu.Unlock()
	defer m.wg.Done()
	ctx, cancel := context.WithTimeout(parent, m.opts.ReadyTimeout)
	defer cancel()
	stop := context.AfterFunc(m.prefetchCtx, cancel)
	defer stop()
	select {
	case m.prefetchSlot <- struct{}{}:
		defer func() { <-m.prefetchSlot }()
	case <-ctx.Done():
		return
	}
	batch := time.Now()
	for _, id := range ids {
		if ctx.Err() != nil || m.prefetchCtx.Err() != nil || m.pool.busy() >= m.pool.size() {
			return
		}
		m.mu.Lock()
		open := m.byAsset[id] != nil
		m.mu.Unlock()
		if open {
			continue
		}
		a, edit, err := m.openInputs(ctx, id)
		if err != nil || a.DevelopReason != "" || a.TrashedAt != "" || ctx.Err() != nil {
			continue
		}
		m.prefetchOne(ctx, &a, edit.Params, batch)
	}
}

func previewLens(params []byte) uint32 {
	if params != nil {
		if flags, err := imaging.LensFlags(params); err == nil {
			return flags
		}
	}
	return imaging.DefaultParamsValue().LensFlags()
}

func (m *Module) prefetchOne(ctx context.Context, a *catalog.Asset, params []byte, batch time.Time) {
	lens := previewLens(params)
	if src := m.openProxy(ctx, a, lens, params == nil, true); src != nil {
		defer m.sources.release(src)
		// A matching proxy is sufficient, even when the root is offline.
		if be, err := m.bases.getShared(ctx, src, src.proxy.Scale, src.proxy.Lens, batch); err == nil {
			m.bases.release(be)
		}
		return
	}
	if ctx.Err() != nil {
		return
	}
	src := m.sources.getShared(m.opts.Source.Key(a), func(ctx context.Context) (Original, error) { return m.opts.Source.Acquire(ctx, a) }, true)
	defer m.sources.release(src)
	if src.wait(ctx) != nil || ctx.Err() != nil {
		return
	}
	if params == nil {
		lens = previewLens(src.defaults)
	}
	if be, err := m.bases.getShared(ctx, src, m.firstPreviewScale(src), lens, batch); err == nil {
		m.bases.release(be)
	}
}
