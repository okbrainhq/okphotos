package develop

import (
	"context"
	"errors"
	"fmt"
	"io"
	"path"
	"strings"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
)

// Original is an asset's original made available to the core: a file on the SSD to map, or the
// synthetic chart at a given size. Release is called once the image opened from it is closed;
// for a cached original it drops the pin that keeps the file from eviction (I5).
type Original struct {
	Path                            string // file for okp_open_path; "" means the synthetic chart
	SyntheticWidth, SyntheticHeight int
	Proxy                           bool // Path is a proxy (.okpx) for okp_open_proxy (WP-E3)
	Release                         func()
}

func (o Original) release() {
	if o.Release != nil {
		o.Release()
	}
}

// Source resolves the originals of assets. Implementations must be safe for concurrent use.
type Source interface {
	// Key is the identity of the asset's pixels: two assets with the same key share one opened
	// image and its bases.
	Key(a *catalog.Asset) string
	// Acquire makes the original available, fetching it into the SSD cache if the source can,
	// and pins it until Original.Release. It may take long (a fetch from a root); ctx bounds
	// it. A missing original whose root is offline is a *RootOfflineError.
	Acquire(ctx context.Context, a *catalog.Asset) (Original, error)
}

// LocalSource is a Source that can tell an original that is at hand from one it would have to
// fetch. AcquireLocal is Acquire without the fetch: an original that is not on this machine's
// SSD is a *RootOfflineError, whatever the state of its root.
type LocalSource interface {
	Source
	AcquireLocal(ctx context.Context, a *catalog.Asset) (Original, error)
}

// AvailableSource is a Source that can tell, without reading the original, whether Acquire
// would find it: on the SSD (inbox or cache) or on a root that is online. A session opened from
// a proxy reports it as capabilities.full_res (WP-E3).
type AvailableSource interface {
	Source
	Available(a *catalog.Asset) bool
}

// RootOfflineError reports that an original is not on the SSD and its root is offline
// (API.md: 503 root_offline with the root's role).
type RootOfflineError struct{ Root string }

func (e *RootOfflineError) Error() string {
	return "the original is not cached and root " + e.Root + " is offline"
}

// SyntheticSource develops every asset as the synthetic test chart (okp_open_synthetic) at the
// asset's recorded size, or Width x Height (default 6000 x 4000) when it has none. It is the
// source that works before real RAW bases exist (WP-A4).
type SyntheticSource struct {
	Width, Height int
}

func (s SyntheticSource) size(a *catalog.Asset) (int, int) {
	w, h := a.Width, a.Height
	if w <= 0 || h <= 0 {
		w, h = s.Width, s.Height
		if w <= 0 || h <= 0 {
			w, h = 6000, 4000
		}
	}
	clamp := func(v int) int { return min(max(v, 16), 16384) }
	return clamp(w), clamp(h)
}

// Key implements Source.
func (s SyntheticSource) Key(a *catalog.Asset) string {
	w, h := s.size(a)
	return syntheticKey(w, h)
}

func syntheticKey(w, h int) string { return fmt.Sprintf("synthetic:%dx%d", w, h) }

// Acquire implements Source.
func (s SyntheticSource) Acquire(_ context.Context, a *catalog.Asset) (Original, error) {
	w, h := s.size(a)
	return Original{SyntheticWidth: w, SyntheticHeight: h}, nil
}

// AcquireLocal implements LocalSource: the chart is always at hand.
func (s SyntheticSource) AcquireLocal(ctx context.Context, a *catalog.Asset) (Original, error) {
	return s.Acquire(ctx, a)
}

// CacheSource reads originals from the SSD cache (internal/cache, kind originals) and pins each
// one while it is open. A miss is fetched with Fetch when it is set (C4 wires the fetch from the
// asset's root); without Fetch, or when Fetch reports the root offline, Acquire fails with a
// *RootOfflineError. Inbox returns the path of an asset that is still in STATE/inbox (not
// stored on a root yet), or "".
type CacheSource struct {
	Cache *cache.Cache
	Fetch func(ctx context.Context, a *catalog.Asset, w io.Writer) error
	Inbox func(a *catalog.Asset) string
	// Online, when set, reports whether the root holding the asset's original is online, so
	// that Fetch would find it (Available).
	Online func(a *catalog.Asset) bool
}

// Available implements AvailableSource: the inbox copy, the cached original, or Fetch with
// an online root.
func (s CacheSource) Available(a *catalog.Asset) bool {
	return s.local(a) || s.Fetch != nil && s.Online != nil && s.Online(a)
}

func (s CacheSource) local(a *catalog.Asset) bool {
	if s.Inbox != nil && a.FileTier() == "" && s.Inbox(a) != "" {
		return true
	}
	return s.Cache.Contains(cache.Originals, originalKey(a))
}

// Key implements Source.
func (s CacheSource) Key(a *catalog.Asset) string { return "sha:" + a.FileSHA() }

func originalKey(a *catalog.Asset) cache.Key {
	// The cache names an original <sha>.<ext> with the import's extension, lower case
	// (STORAGE.md 4); an extension it would refuse is stored as "bin".
	ext := cache.NormExt(path.Ext(a.FileName()))
	if len(ext) > 16 || strings.Trim(ext, "abcdefghijklmnopqrstuvwxyz0123456789") != "" {
		ext = ""
	}
	return cache.Key{SHA: a.FileSHA(), Ext: ext}
}

// Acquire implements Source.
func (s CacheSource) Acquire(ctx context.Context, a *catalog.Asset) (Original, error) {
	return s.acquire(ctx, a, s.Fetch)
}

// AcquireLocal implements LocalSource: the inbox copy or the cached original, never a fetch.
func (s CacheSource) AcquireLocal(ctx context.Context, a *catalog.Asset) (Original, error) {
	return s.acquire(ctx, a, nil)
}

func (s CacheSource) acquire(ctx context.Context, a *catalog.Asset, fetch func(context.Context, *catalog.Asset, io.Writer) error) (Original, error) {
	if s.Inbox != nil && a.FileTier() == "" {
		if p := s.Inbox(a); p != "" {
			return Original{Path: p}, nil
		}
	}
	key := originalKey(a)
	h, err := s.Cache.Get(cache.Originals, key)
	if errors.Is(err, cache.ErrNotFound) {
		if fetch == nil {
			return Original{}, &RootOfflineError{Root: rootOf(a)}
		}
		h, err = s.Cache.GetOrFetch(ctx, cache.Originals, key, func(ctx context.Context, w io.Writer) error {
			// Root transfers (including okdisk) may only check ctx before
			// starting. Stop at the next write and never commit a partial file.
			err := fetch(ctx, a, fetchWriter{ctx, w})
			if ctx.Err() != nil {
				return ctx.Err()
			}
			return err
		})
	}
	if err != nil {
		return Original{}, err
	}
	return Original{Path: h.Path(), Release: h.Release}, nil
}

func rootOf(a *catalog.Asset) string {
	if t := a.FileTier(); t != "" {
		return t
	}
	return "working"
}

type fetchWriter struct {
	ctx context.Context
	io.Writer
}

func (w fetchWriter) Write(p []byte) (int, error) {
	if err := w.ctx.Err(); err != nil {
		return 0, err
	}
	return w.Writer.Write(p)
}
