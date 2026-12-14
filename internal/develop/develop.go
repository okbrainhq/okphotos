// Package develop is the Develop side of the daemon (WP-C3, docs/API.md section 6): render
// sessions over a shared base cache, latest-wins rendering on a bounded worker pool, the
// histogram, stored edits with revisions and history, paste and sync, presets, and export jobs.
//
// # Layout
//
//	develop.go   Module, Options, Register (the routes of docs/API.md 12 owned by C3)
//	source.go    Source: where an asset's original comes from (synthetic chart, SSD cache)
//	cache.go     the source cache (open images, pinned originals) and the base cache
//	pool.go      the render worker pool
//	prefetch.go  predictive filmstrip warmup (no session)
//	session.go   sessions: open, warm, close, idle and LRU limits, latest wins
//	render.go    POST /api/develop/{open,close,render,histogram,wb-pick}, GET /api/dev/chart
//	edits.go     GET/PUT /api/assets/{id}/edit, history, POST /api/edits/paste
//	groups.go    parameter groups (API.md 6.5) and merging
//	presets.go   /api/presets
//	export.go    POST /api/export and the export job
//	errors.go    error mapping to docs/API.md 11
//
// # Design
//
// An open photo is a session. A session holds its source (the opened okp_image and, for a
// real file, a pin on the cached original: invariant I5) and its preview base, the base image at
// the scale whose long edge first reaches Options.PreviewEdge. Sources and bases live in two
// caches shared by all sessions, filmstrip hints and the chart endpoint:
//
//   - the source cache, keyed by the source's identity (the asset's SHA-256, or the chart
//     size), opens each original once; an entry lives while a session or a base uses it;
//   - the base cache, keyed by (source, scale, lens flags), builds each base once (single
//     flight) and is bounded in bytes: a base is admitted only if the bases in use plus the
//     new one fit under Options.BaseCacheBytes, after evicting unused bases least recently used
//     first. Unused bases are also dropped after Options.BaseIdle.
//
// A render picks the coarsest base that still covers the view's pixel density
// (docs/PIPELINE.md 7), from the preview scale down to scale 1 for 1:1, and falls back to a
// coarser one when a finer base does not fit in the cache. Every build, render, histogram and
// encode runs inside one slot of the worker pool (Options.Workers), so any number of tabs
// cannot oversubscribe the cores.
//
// Latest wins (API.md 6.3): each session keeps the highest seq seen per counter (render,
// histogram). A newer request cancels the one in flight through its okp_cancel flag; the
// cancelled request answers 409 superseded and its worker slot is free within the core's
// cancellation latency (one output row).
//
// # Seams
//
//   - The catalog comes from Options.Catalog (libraryapi.Library.Use: C2 owns opening it and
//     swapping it on restore). Before a library exists the server's no_library gate answers for
//     every endpoint here. Edit writes call Options.EditsChanged (libraryapi.API.PlanChanged).
//   - Originals come from Options.Source. SyntheticSource (every asset is the test chart at the
//     asset's size) is what renders today; CacheSource reads originals from internal/cache and
//     pins them while a session lives, and renders once WP-A4 delivers real bases.
//   - Image defaults are the core's (okp_params_default: camera crop and Q2 preview settings).
//     An open session has them from its original or proxy. For an asset
//     that is not open (paste from or onto an asset without a stored edit) the module opens
//     the original when it is at hand without a fetch (inbox or SSD cache) and asks the core;
//     an original that would have to be fetched from a root gets the generic defaults.
//     Options.ImageDefaults replaces that lookup.
//   - Export calls okp_export (WP-A8b). While the core answers not_implemented, JPEG export
//     renders with okp_render + okp_jpeg_encode instead (no ICC, EXIF or output sharpening).
package develop

import (
	"context"
	"log"
	"os"
	"runtime"
	"strings"
	"sync"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/jobs"
	"okphotos/internal/server"
	"okphotos/internal/server/events"
)

// CatalogProvider runs fn with the open catalog, like libraryapi.Library.Use: the catalog stays
// open until fn returns and fn must not keep it (a restore swaps the catalog between calls). When
// there is no catalog it returns server.ErrNoLibrary, or an *server.HTTPError such as the 503 of
// a restore in progress, without calling fn; otherwise it returns fn's error.
type CatalogProvider func(fn func(*catalog.Catalog) error) error

// Options configure the module. Zero values select the defaults.
type Options struct {
	// Catalog is required.
	Catalog CatalogProvider
	// EditsChanged, when set, is called after a write changed edits (PUT edit, paste); the
	// daemon wires it to libraryapi.API.PlanChanged (sidecars are out of date). Must not block.
	EditsChanged func()
	// OnEditsSaved, when set, is called after a write commits changed edits (PUT edit save or
	// reset, or bulk paste) with the updated asset IDs. Must not block.
	OnEditsSaved func(assetIDs []int64)
	// Source resolves originals. Default SyntheticSource{}.
	Source Source
	// ImageDefaults, when set, returns the full image-default params of an asset that is not
	// open in a session (paste from or onto an asset without a stored edit). It is called
	// outside catalog transactions. Default: Module.fileDefaults, which reads them from the
	// original when that is at hand (WP-A7); the import does not record the camera crop in
	// the catalog, which would make this a catalog read.
	ImageDefaults func(ctx context.Context, assetID int64) ([]byte, error)
	// OnRender, when set, is called with the timing of every render answered with a frame.
	OnRender func(RenderTiming)
	// ExportFileMode, when not zero, is the permission of every exported file, and
	// ExportDirMode that of every folder an export creates (folders that exist are left as they
	// are). Exports are the user's files outside the library: the daemon, which runs with umask
	// 077 to keep its own files private, sets them from the umask it was started with. Zero
	// keeps what os.CreateTemp (0600) and os.MkdirAll(0755) under the process umask give.
	ExportFileMode, ExportDirMode os.FileMode

	// Workers is the number of render slots. Default min(NumCPU, 8).
	Workers int
	// BaseCacheBytes caps the memory of all bases. Default: an eighth of physical memory,
	// between 512 MiB and 4 GiB.
	BaseCacheBytes int64
	// BaseIdle drops a base nobody used for this long. Default 2 minutes.
	BaseIdle time.Duration
	// MaxSessions is the number of open sessions (API.md 6.2: 4).
	MaxSessions int
	// SessionIdle closes a session without a call for this long (API.md 6.2: 10 minutes).
	SessionIdle time.Duration
	// PreviewEdge is the long edge the preview base must reach. Default 2048.
	PreviewEdge int
	// ReadyTimeout bounds how long a render waits for the base (API.md 6.3: 30 s).
	ReadyTimeout time.Duration
	// OpenWait bounds how long open waits for the original to be opened before it answers
	// with what the catalog knows. Default 150 ms.
	OpenWait time.Duration

	// Proxies, when set, is the SSD cache that holds proxies (kind cache.Proxies, WP-E3):
	// sessions open from them and write them. nil disables proxies.
	Proxies *cache.Cache
	// ProxyWriteDelay is how long after a preview base is built its proxy is written, so the
	// write does not compete with the first frames. Default 1 s.
	ProxyWriteDelay time.Duration
	// OnProxy, when set, is called after each proxy written.
	OnProxy func(ProxyEvent)
	// FullResPoll is how often a session opened from a proxy without its original checks
	// whether the original became available (develop event with full_res). Default 2 s.
	FullResPoll time.Duration

	// Core is the C core context. Default: the server's.
	Core *imaging.Context
	// Logf is the daemon log. Default: the server's logger.
	Logf func(format string, args ...any)
}

func (o *Options) defaults() {
	if o.Source == nil {
		o.Source = SyntheticSource{}
	}
	if o.Workers <= 0 {
		o.Workers = min(runtime.NumCPU(), 8)
	}
	if o.BaseCacheBytes <= 0 {
		o.BaseCacheBytes = defaultBaseCacheBytes()
	}
	if o.BaseIdle <= 0 {
		o.BaseIdle = 2 * time.Minute
	}
	if o.MaxSessions <= 0 {
		o.MaxSessions = 4
	}
	if o.SessionIdle <= 0 {
		o.SessionIdle = 10 * time.Minute
	}
	if o.PreviewEdge <= 0 {
		o.PreviewEdge = 2048
	}
	if o.ReadyTimeout <= 0 {
		o.ReadyTimeout = 30 * time.Second
	}
	if o.OpenWait <= 0 {
		o.OpenWait = 150 * time.Millisecond
	}
	if o.Logf == nil {
		o.Logf = log.Printf
	}
	if o.ProxyWriteDelay <= 0 {
		o.ProxyWriteDelay = time.Second
	}
	if o.FullResPoll <= 0 {
		o.FullResPoll = 2 * time.Second
	}
}

// defaultBaseCacheBytes is an eighth of physical memory, clamped to 512 MiB..4 GiB.
func defaultBaseCacheBytes() int64 {
	const lo, hi = 512 << 20, 4 << 30
	return min(max(physicalMemory()/8, lo), hi)
}

// Jobs starts export jobs; *server.Server implements it.
type Jobs interface {
	StartJob(kind jobs.Kind, fn jobs.Func) (jobs.Job, *server.HTTPError)
}

// Module is the Develop API. Create it with Register (or New for tests).
type Module struct {
	opts    Options
	core    *imaging.Context
	pub     events.Publisher
	jobs    Jobs
	exclude func() []string // directories an export may not write into

	pool           *pool
	sources        *sourceCache
	bases          *baseCache
	proxySlot      chan struct{} // one proxy write at a time
	renditionSlots chan struct{} // bounds concurrent rendition source fetches/opens

	prefetchSlot  chan struct{}
	prefetchQueue chan struct{}
	prefetchCtx   context.Context
	stopPrefetch  context.CancelFunc
	shutdownOnce  sync.Once

	ctx    context.Context // module lifetime: background opens and builds
	cancel context.CancelFunc
	wg     sync.WaitGroup

	mu       sync.Mutex
	sessions map[string]*session
	byAsset  map[int64]*session
	closed   bool
}

// New builds a module without HTTP routes (Register is the usual entry point).
func New(core *imaging.Context, pub events.Publisher, jm Jobs, opts Options) *Module {
	opts.defaults()
	if opts.Core != nil {
		core = opts.Core
	}
	if pub == nil {
		pub = events.Discard
	}
	m := &Module{opts: opts, core: core, pub: pub, jobs: jm, sessions: map[string]*session{}, byAsset: map[int64]*session{}}
	m.exclude = func() []string { return nil }
	m.ctx, m.cancel = context.WithCancel(context.Background())
	m.prefetchCtx, m.stopPrefetch = context.WithCancel(m.ctx)
	m.prefetchSlot = make(chan struct{}, 1)
	m.prefetchQueue = make(chan struct{}, 2)
	m.pool = newPool(opts.Workers)
	m.proxySlot = make(chan struct{}, 1)
	m.renditionSlots = make(chan struct{}, opts.Workers)
	m.sources = newSourceCache(m)
	m.bases = newBaseCache(m, opts.BaseCacheBytes)
	m.pool.yield = m.bases.yieldPrefetch
	m.wg.Add(1)
	go m.janitor()
	return m
}

// Register creates the module and installs the C3 endpoints of docs/API.md section 12 on the
// server, the chart renderer of GET /api/dev/chart, and a shutdown hook that closes the module
// before the core context is freed.
func Register(srv *server.Server, opts Options) *Module {
	if opts.Logf == nil {
		opts.Logf = srv.Logger().Printf
	}
	m := New(srv.Core(), srv.Events(), srv, opts)
	m.exclude = func() []string {
		r := srv.Settings().Get().Roots
		out := []string{srv.StateDir(), srv.CacheDir()}
		for _, role := range []string{"working", "picked", "backup"} {
			if p := r.Get(role); p != "" && !strings.HasPrefix(p, "okdisk://") {
				out = append(out, p)
			}
		}
		return out
	}
	srv.Handle("GET", "/api/assets/{id}/edit", m.handleGetEdit)
	srv.Handle("PUT", "/api/assets/{id}/edit", m.handlePutEdit)
	srv.Handle("GET", "/api/assets/{id}/edit/history", m.handleHistory)
	srv.Handle("POST", "/api/develop/open", m.handleOpen)
	srv.Handle("POST", "/api/develop/prefetch", m.handlePrefetch)
	srv.Handle("POST", "/api/develop/close", m.handleClose)
	srv.Handle("POST", "/api/develop/render", m.handleRender)
	srv.Handle("POST", "/api/develop/histogram", m.handleHistogram)
	srv.Handle("POST", "/api/develop/wb-pick", m.handleWBPick)
	srv.Handle("POST", "/api/edits/paste", m.handlePaste)
	srv.Handle("GET", "/api/presets", m.handleListPresets)
	srv.Handle("POST", "/api/presets", m.handleSavePreset)
	srv.Handle("DELETE", "/api/presets/{id}", m.handleDeletePreset)
	srv.Handle("GET", "/api/export/presets", m.handleListExportPresets)
	srv.Handle("POST", "/api/export/presets", m.handleSaveExportPreset)
	srv.Handle("DELETE", "/api/export/presets/{id}", m.handleDeleteExportPreset)
	srv.Handle("GET", "/api/export/gpu", m.handleExportGPU)
	srv.Handle("POST", "/api/export", m.handleExport)
	srv.SetChartRenderer(m.RenderChart)
	srv.OnShutdown(m.Close)
	return m
}

// Close ends every session, stops background work and frees every base and image. Requests
// still running get session_gone. It is idempotent.
func (m *Module) Close() {
	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		return
	}
	m.closed = true
	all := make([]*session, 0, len(m.sessions))
	for _, s := range m.sessions {
		all = append(all, s)
	}
	m.mu.Unlock()
	for _, s := range all {
		m.closeSession(s)
	}
	m.cancel()
	m.wg.Wait()
	m.bases.closeAll()
}

// janitor closes idle sessions and drops idle bases.
func (m *Module) janitor() {
	defer m.wg.Done()
	every := min(m.opts.SessionIdle/4, m.opts.BaseIdle/4, 30*time.Second)
	t := time.NewTicker(max(every, 10*time.Millisecond))
	defer t.Stop()
	full := time.NewTicker(max(m.opts.FullResPoll, 10*time.Millisecond))
	defer full.Stop()
	for {
		select {
		case <-m.ctx.Done():
			return
		case now := <-t.C:
			m.closeIdleSessions(now)
			m.bases.evictIdle(now)
		case <-full.C:
			m.pollFullRes()
		}
	}
}

// Stats is a snapshot of the module's resources, for tests and diagnostics.
type Stats struct {
	Sessions       int
	Workers        int   // pool size
	WorkersBusy    int   // slots in use now
	WorkersPeak    int   // most slots ever in use at once
	Bases          int   // bases in the cache (built or building)
	BaseBytes      int64 // their bytes
	BaseBytesPeak  int64 // most bytes ever held
	BaseCacheBytes int64 // the cap
	Sources        int   // open originals
}

// Stats returns a snapshot.
func (m *Module) Stats() Stats {
	m.mu.Lock()
	n := len(m.sessions)
	m.mu.Unlock()
	st := Stats{Sessions: n, Workers: m.pool.size(), WorkersBusy: m.pool.busy(), WorkersPeak: m.pool.peakBusy(),
		BaseCacheBytes: m.opts.BaseCacheBytes}
	st.Bases, st.BaseBytes, st.BaseBytesPeak = m.bases.stats()
	st.Sources = m.sources.count()
	return st
}
