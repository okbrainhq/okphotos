// Package storageapi is the storage, import, backup, file-browser and settings part of the HTTP
// API (WP-C4): docs/API.md sections 7, 8, 9 and 10, every endpoint whose owner is C4 in section
// 12. It also owns the daemon's storage side: the three roots (internal/fsx), the storage engine
// (internal/storage), the import pipeline (internal/ingest) and the backup service
// (internal/backup), opened when a library exists and swapped when the roots change or a backup
// is restored.
//
// Wiring (cmd/okphotosd/modules.go):
//
//	backup.Recover(state, settings, nil)                   // before the catalog is opened
//	lib, _ := libraryapi.OpenLibrary(state, nil)
//	library := libraryapi.Register(srv, lib, …)
//	st, _ := storageapi.Register(srv, storageapi.Options{Library: lib, API: library, Cache: ssd, Ctl: ctl})
//	develop.Register(srv, develop.Options{…, Source: develop.CacheSource{Cache: ssd, Fetch: st.FetchOriginal, Inbox: st.InboxOriginal}})
//
// # The library session
//
// While a library exists the Service keeps a session: the catalog (C2's Library), one fsx
// volume per configured root, the engine with its recovery, executor and policies, and an
// ingest.Ingester. The session is opened at start (recovery: operations resume, unfinished
// batches get a storage_apply job, interrupted imports resume as new import jobs with the same
// import_id), on the first PUT /api/storage/roots (which creates the library), after a change of
// the roots or of transfers_per_root / watchdog_seconds, and after a restore. It is closed in
// the reverse order: monitors, engine (it stops between steps; nothing is lost).
//
// Import hands each new asset to the engine through an indirection (Service.storer) that always
// reaches the current engine, so an import keeps running across a session change. The engine's
// AfterBatch hook asks the backup service for an after-apply backup. C2's plan source is the
// engine's planner (storage.PlanEvent), so the `plan` event, GET /api/status and
// GET /api/storage/plan carry the same plan_id.
//
// # Restore
//
// POST /api/backup/restore runs B6's backup.Service.Restore with a Handover: Detach closes the
// session and starts C2's Library.Replace, whose swap callback waits while B6 swaps the files
// (catalog endpoints answer 503 unavailable meanwhile; the event stream and the job endpoints keep
// answering); Attach lets Replace open the installed catalog. Then the Service writes the backup
// root the restore came from into config.json, copies the paths and settings into the catalog,
// opens a new session (root events) and starts the quick verify when WP-B7's Verifier is plugged
// in and both tier roots are online. Otherwise the restored catalog keeps backup.ReconcileNeeded
// and the next start runs that verify (reconcileAtStart).
//
// # WP-B7
//
// Verify, add in place and repair plans are WP-B7's (internal/reconcile). Options.Reconcile
// takes them through the small interfaces of reconcile.go, and its Attach hook follows the
// library sessions; cmd/okphotosd plugs internal/reconcile in (cmd/okphotosd/reconcile.go).
// Without it, POST /api/storage/verify and POST /api/import/in-place answer 501 not_implemented
// with owner B7 and repair plan ids are stale.
package storageapi

import (
	"context"
	"errors"
	"log"
	"net/http"
	"sync"
	"time"

	"okphotos/internal/backup"
	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/ingest"
	"okphotos/internal/jobs"
	"okphotos/internal/server"
	"okphotos/internal/server/config"
	"okphotos/internal/server/events"
	"okphotos/internal/server/libraryapi"
	"okphotos/internal/sharedpreview"
	"okphotos/internal/storage"
)

// Options are the dependencies of Register besides the server.
type Options struct {
	// Library is C2's catalog holder; API is C2's registered API (plan source, PlanChanged).
	Library *libraryapi.Library
	API     *libraryapi.API
	// Cache is the SSD cache shared with C2 and C3.
	Cache *cache.Cache
	// Ctl is the path of okphotoctl for the first decode of imported RAW and TIFF files. Empty:
	// those files import without metadata and preview.
	Ctl string
	// Render renders the preview and thumbnail of a RAW whose embedded JPEG is missing or
	// smaller than the preview size (ingest.Config.Render; the daemon passes ingest.CtlRender
	// once the core builds real bases). It serves imports and every file found on a root (add in
	// place, the adopt repair). Nil: embedded previews only.
	Render ingest.RenderFunc
	// Reconcile is WP-B7's verify, add in place and repair plans; any part may be nil.
	Reconcile Reconcile

	// OpenVolume opens one root. Default fsx.Open; test daemons pass fsx.OpenFromEnv.
	OpenVolume func(fsx.Config) (fsx.Volume, error)
	// Probe sizes the probe of a root (default: STORAGE.md 5.3, 4 KiB and 64 MiB).
	Probe fsx.ProbeOptions
	// RootPoll is how often every root's marker is checked again (default 5 s), so a root that
	// is unmounted while idle is reported, and one that comes back is noticed.
	RootPoll time.Duration
	// ScanTTL is how long a finished scan is kept (default one hour, docs/API.md 7).
	ScanTTL time.Duration
	// CacheEvery is how often the `cache` event is considered (default 2 s, docs/API.md 2).
	CacheEvery time.Duration
	// FreeBytes measures free space for the inbox high-water mark (tests). Default cache.FreeBytes.
	FreeBytes func(path string) (int64, error)
	// EngineConfig, when set, may adjust the engine configuration before storage.New (tests:
	// backoff, root poll).
	EngineConfig func(*storage.Config)
	// BackupOptions, when set, may adjust the backup service options before backup.New (tests).
	BackupOptions func(*backup.Options)
	// PreviewFallback is an optional fallback renderer for shared previews (also settable via
	// SetRenditionFallback after Register).
	PreviewFallback libraryapi.Renditions
	// PreviewEngineConfig, when set, may adjust sharedpreview.Config before sharedpreview.New
	// (tests).
	PreviewEngineConfig func(*sharedpreview.Config)
}

// Service is the registered storage API and the daemon's storage side.
type Service struct {
	srv     *server.Server
	opt     Options
	lib     *libraryapi.Library
	api     *libraryapi.API
	cfg     *config.Store
	pub     events.Publisher
	jm      *jobs.Manager
	log     *log.Logger
	cache   *cache.Cache
	state   string
	started time.Time
	bk      *backup.Service

	ctx    context.Context // ends at shutdown
	cancel context.CancelFunc
	wg     sync.WaitGroup // background goroutines of the Service

	// opMu serialises what changes the session: PUT roots, PUT settings, the restore hand-over,
	// shutdown.
	opMu sync.Mutex

	mu      sync.Mutex
	sess    *session
	ready   chan struct{} // closed while a session with an engine is open
	closed  bool
	probes  map[fsx.Role]*fsx.ProbeResult
	scans   map[string]*scanEntry
	scanSeq int
	paused  map[string]bool // import id → waiting at the inbox high-water mark

	// importMu makes "no import job runs" and "start one" atomic for POST /api/import.
	importMu sync.Mutex

	// Shared preview fallback renderer (set via Options.PreviewFallback or SetRenditionFallback).
	fbMu     sync.Mutex
	fallback libraryapi.Renditions

	// Interactive browsing activity (Render / Warm) so background preview workers yield.
	fgMu     sync.Mutex
	fgActive int
	fgIdle   chan struct{}
}

// Register opens the storage side for the library that exists (if any), installs every C4
// endpoint of docs/API.md section 12 and the hooks other packages need (plan source, status,
// input), and closes it all at shutdown.
func Register(srv *server.Server, opt Options) (*Service, error) {
	if opt.Library == nil || opt.API == nil || opt.Cache == nil {
		return nil, errors.New("storageapi: Options need Library, API and Cache")
	}
	if opt.OpenVolume == nil {
		opt.OpenVolume = func(c fsx.Config) (fsx.Volume, error) { return fsx.Open(c) }
	}
	if opt.RootPoll <= 0 {
		opt.RootPoll = 5 * time.Second
	}
	if opt.ScanTTL <= 0 {
		opt.ScanTTL = time.Hour
	}
	if opt.CacheEvery <= 0 {
		opt.CacheEvery = 2 * time.Second
	}
	if opt.FreeBytes == nil {
		opt.FreeBytes = cache.FreeBytes
	}
	ctx, cancel := context.WithCancel(context.Background())
	s := &Service{
		srv: srv, opt: opt, lib: opt.Library, api: opt.API, cfg: srv.Settings(), pub: srv.Events(),
		jm: srv.Jobs(), log: srv.Logger(), cache: opt.Cache, state: srv.StateDir(), started: time.Now().UTC(),
		ctx: ctx, cancel: cancel,
		ready:    make(chan struct{}),
		probes:   map[fsx.Role]*fsx.ProbeResult{},
		scans:    map[string]*scanEntry{},
		paused:   map[string]bool{},
		fallback: opt.PreviewFallback,
	}
	bo := backup.Options{
		StateDir: s.state,
		TempDir:  s.srv.TempDir,
		Catalog:  s.catalog,
		Root:     s.backupVolume,
		Config:   s.cfg,
		Jobs:     s.jm,
		Events:   s.pub,
		Logf:     s.log.Printf,
	}
	if opt.BackupOptions != nil {
		opt.BackupOptions(&bo)
	}
	bk, err := backup.New(bo)
	if err != nil {
		cancel()
		return nil, err
	}
	s.bk = bk
	s.loadProbes()
	if err := s.applyCaps(s.cfg.Get().Settings); err != nil {
		s.log.Printf("cache caps: %v", err)
	}

	s.opMu.Lock()
	err = s.openSession(true)
	s.opMu.Unlock()
	if err != nil {
		cancel()
		return nil, err
	}
	bk.Start()
	s.reconcileAtStart()

	s.api.SetPlanSource(s.planEvent)
	s.api.SetRenditions(s.Renditions())
	s.api.SetDuplicator(s)
	s.lib.SetStatusHook(s.statusHook)
	s.cache.SetOnEvict(s.onCacheEvict)
	srv.OnInput(s.touch)
	for _, r := range s.routes() {
		srv.Handle(r.method, r.pattern, r.h)
	}
	s.wg.Add(2)
	go s.cacheLoop()
	go s.scanJanitor()
	srv.OnShutdown(s.shutdown)
	return s, nil
}

// shutdown runs once requests and jobs have stopped (server.OnShutdown): the backup scheduler,
// then the session (monitors, engine). C2's hook closes the catalog after this one.
func (s *Service) shutdown() {
	s.opMu.Lock()
	defer s.opMu.Unlock()
	s.mu.Lock()
	s.closed = true
	s.mu.Unlock()
	s.cancel()
	s.cache.SetOnEvict(nil)
	s.bk.Close()
	s.closeSession()
	s.wg.Wait()
	s.srv.OnInput(nil)
}

type routeDef struct {
	method, pattern string
	h               server.HandlerFunc
}

// routes is this package's part of the endpoint index of docs/API.md section 12.
func (s *Service) routes() []routeDef {
	return []routeDef{
		{"GET", "/api/fs/list", s.getFSList},
		{"GET", "/api/import/sources", s.getImportSources},
		{"POST", "/api/import/scan", s.postImportScan},
		{"GET", "/api/import/scan/{scan_id}", s.getImportScan},
		{"GET", "/api/import/scan/{scan_id}/items", s.getImportScanItems},
		{"GET", "/img/scan/{scan_id}/{index}", s.getScanThumb},
		{"POST", "/api/import", s.postImport},
		{"POST", "/api/import/in-place", s.postImportInPlace},
		{"GET", "/api/storage/roots", s.getRoots},
		{"PUT", "/api/storage/roots", s.putRoots},
		{"POST", "/api/storage/roots/probe", s.postProbe},
		{"GET", "/api/storage/plan", s.getPlan},
		{"GET", "/api/storage/plan/items", s.getPlanItems},
		{"POST", "/api/storage/apply", s.postApply},
		{"GET", "/api/storage/ops", s.getOps},
		{"POST", "/api/storage/ops/retry", s.postOpsRetry},
		{"GET", "/api/storage/cache", s.getCache},
		{"POST", "/api/storage/cache/evict", s.postCacheEvict},
		{"POST", "/api/storage/previews/warm", s.postPreviewsWarm},
		{"POST", "/api/storage/previews/build", s.postPreviewsBuild},
		{"GET", "/api/storage/temp", s.getTemp},
		{"PUT", "/api/storage/temp", s.putTemp},
		{"POST", "/api/storage/verify", s.postVerify},
		{"POST", "/api/storage/trash/empty", s.postTrashEmpty},
		{"POST", "/api/storage/rebuild", s.postRebuild},
		{"POST", "/api/storage/rebuild/install", s.postRebuildInstall},
		{"GET", "/api/backup", s.getBackup},
		{"POST", "/api/backup/run", s.postBackupRun},
		{"POST", "/api/backup/restore", s.postRestore},
		{"GET", "/api/backup/snapshots", s.getSnapshots},
		{"GET", "/api/settings", s.getSettings},
		{"PUT", "/api/settings", s.putSettings},
	}
}

// Backup returns the backup service (tests, tools).
func (s *Service) Backup() *backup.Service { return s.bk }

// Engine returns the storage engine of the current session, or nil (no library, or a tier root
// is not configured).
func (s *Service) Engine() *storage.Engine {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.sess == nil {
		return nil
	}
	return s.sess.eng
}

// touch is the server's input hook: the idle apply policy counts from it.
func (s *Service) touch() {
	if eng := s.Engine(); eng != nil {
		eng.Touch()
	}
}

// catalog is backup.Options.Catalog: the open catalog, or nil.
func (s *Service) catalog() *catalog.Catalog {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.sess == nil {
		return nil
	}
	return s.sess.cat
}

// backupVolume is backup.Options.Root: the configured backup root, or nil.
func (s *Service) backupVolume() fsx.Volume {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.sess == nil {
		return nil
	}
	return s.sess.vols[fsx.RoleBackup]
}

// PreviewVolume returns the configured previews root volume of the current session, or nil.
func (s *Service) PreviewVolume() fsx.Volume {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.sess == nil {
		return nil
	}
	return s.sess.vols[fsx.RolePreviews]
}

// current returns the session, or nil.
func (s *Service) current() *session {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.sess
}

// need returns the session for an endpoint that needs the library (the server's gate has
// already checked that one exists; this covers the moments of a swap).
func (s *Service) need() (*session, *server.HTTPError) {
	sess := s.current()
	if sess == nil {
		if s.lib.ID() == "" {
			return nil, noLibrary()
		}
		return nil, server.NewError(http.StatusServiceUnavailable, "unavailable", "the library is being reopened; try again")
	}
	return sess, nil
}

// needEngine is need for endpoints that need the storage engine (both tier roots configured).
func (s *Service) needEngine() (*session, *server.HTTPError) {
	sess, herr := s.need()
	if herr != nil {
		return nil, herr
	}
	if sess.eng == nil {
		role := fsx.RoleWorking
		if sess.vols[role] != nil {
			role = fsx.RolePicked
		}
		return nil, server.NewError(http.StatusServiceUnavailable, "root_offline",
			"the working and picked roots are not both configured; set them in Settings").With("root", string(role))
	}
	return sess, nil
}

// waitEngine returns the current engine, waiting while a session is being reopened.
func (s *Service) waitEngine(ctx context.Context) (*storage.Engine, error) {
	for {
		s.mu.Lock()
		if s.sess != nil && s.sess.eng != nil {
			eng := s.sess.eng
			s.mu.Unlock()
			return eng, nil
		}
		ready, closed := s.ready, s.closed
		s.mu.Unlock()
		if closed {
			return nil, storage.ErrClosed
		}
		select {
		case <-ready:
		case <-ctx.Done():
			return nil, ctx.Err()
		case <-s.ctx.Done():
			return nil, storage.ErrClosed
		}
	}
}

// storer is ingest.Storer for every import: it reaches the engine of the current session, so a
// session change (roots, settings) under a running import does not fail its hand-offs.
type storer struct{ s *Service }

func (st storer) Store(ctx context.Context, assetID int64, inboxPath string) error {
	eng, err := st.s.waitEngine(ctx)
	if err != nil {
		return err
	}
	return eng.Storer().Store(ctx, assetID, inboxPath)
}

// planEvent is C2's plan source: the engine's plan, or C2's provisional one while no engine
// runs.
func (s *Service) planEvent(ctx context.Context, c *catalog.Catalog) (events.PlanData, error) {
	if eng := s.Engine(); eng != nil {
		p, err := eng.Plan(ctx)
		if err != nil {
			return events.PlanData{}, err
		}
		return storage.PlanEvent(p), nil
	}
	return libraryapi.ProvisionalPlan(ctx, c)
}

// statusHook completes the library member of GET /api/status with the live root states and
// the engine's plan numbers.
func (s *Service) statusHook(ctx context.Context, c *catalog.Catalog, st *server.LibraryStatus) error {
	f := s.cfg.Get()
	sess := s.current()
	st.Roots = st.Roots[:0]
	for _, role := range fsx.Roles {
		rs := server.RootStatus{Role: string(role), State: "unset"}
		if p := f.Roots.Get(string(role)); p != "" {
			p := p
			rs.Path, rs.State = &p, string(fsx.StatusOffline)
			if sess != nil && sess.vols[role] != nil {
				rs.State = string(sess.vols[role].State().Status)
			}
		}
		st.Roots = append(st.Roots, rs)
	}
	if sess != nil && sess.eng != nil {
		es, err := sess.eng.Status(ctx)
		if err != nil {
			return err
		}
		st.PendingOps, st.HeldDemotions = es.PendingOps, es.HeldDemotions
	}
	return nil
}

// syncCatalogConfig copies the root paths and the settings object of config.json into the
// catalog (STORAGE.md 7.1), so that every backup snapshot carries them.
func (s *Service) syncCatalogConfig(ctx context.Context, c *catalog.Catalog) error {
	if c == nil {
		return nil
	}
	f := s.cfg.Get()
	raw, err := jsonString(f.Settings)
	if err != nil {
		return err
	}
	return c.SetSettings(ctx, map[string]string{
		catalog.SettingRootWorking: f.Roots.Get("working"),
		catalog.SettingRootPicked:  f.Roots.Get("picked"),
		catalog.SettingRootBackup:  f.Roots.Get("backup"),
		catalog.SettingConfig:      raw,
	})
}

func (s *Service) logf(format string, args ...any) { s.log.Printf("storage api: "+format, args...) }

// errorf is a coded error for job results.
func errorf(code, format string, args ...any) error { return jobs.Errorf(code, format, args...) }
