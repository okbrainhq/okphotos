package storageapi

import (
	"context"
	"errors"
	"sync"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/ingest"
	"okphotos/internal/jobs"
	"okphotos/internal/server"
	"okphotos/internal/server/config"
	"okphotos/internal/server/events"
	"okphotos/internal/sharedpreview"
	"okphotos/internal/storage"
)

// session is the storage side of one open library.
type session struct {
	id    string
	cat   *catalog.Catalog
	vols  map[fsx.Role]fsx.Volume // configured roots only
	paths map[fsx.Role]string
	eng   *storage.Engine // nil unless both tier roots are configured
	ing   *ingest.Ingester

	ctx         context.Context
	cancel      context.CancelFunc
	preview     *sharedpreview.Engine
	publisher   *previewPublisher
	bgEnsureSem chan struct{}
	bgMu        sync.Mutex
	bgClosing   bool
	bgWG        sync.WaitGroup

	stop   chan struct{}
	wg     sync.WaitGroup
	detach func() // Options.Reconcile.Attach's
}

// rootPaths are the configured roots as fsx paths (ingest refuses or reports sources by them).
func (ss *session) rootPaths() map[fsx.Role]fsx.RootPath {
	out := map[fsx.Role]fsx.RootPath{}
	for role, v := range ss.vols {
		out[role] = v.Path()
	}
	return out
}

// rootPath turns a configured path into an fsx path (it enters fsx through UnmarshalText, the
// way the package documentation allows).
func rootPath(p string) (fsx.RootPath, error) {
	var rp fsx.RootPath
	err := rp.UnmarshalText([]byte(p))
	return rp, err
}

func (s *Service) fsxConfig(path fsx.RootPath, id string, role fsx.Role, st config.Settings) fsx.Config {
	return fsx.Config{Path: path, LibraryID: id, Role: role, Transfers: st.TransfersPerRoot,
		StallTimeout: time.Duration(st.WatchdogSeconds) * time.Second}
}

// engineSettings is storage.Config.Settings: the current config.json values.
func (s *Service) engineSettings() storage.Settings {
	st := s.cfg.Get().Settings
	return storage.Settings{ApplyPolicy: st.Apply.Policy, ApplyAt: st.Apply.At, IdleMinutes: st.Apply.IdleMinutes,
		AutoDemote: st.AutoDemote, Verify: fsx.VerifyMode(st.Verify)}
}

// newIngester makes the import pipeline for a session with the current settings.
func (s *Service) newIngester(ss *session) (*ingest.Ingester, error) {
	libID := ss.id
	return ingest.New(ingest.Config{
		Catalog:      ss.cat,
		Cache:        s.cache,
		StateDir:     s.state,
		CacheDir:     s.srv.CacheDir(),
		Roots:        ss.rootPaths(),
		Ctl:          s.opt.Ctl,
		Render:       s.opt.Render,
		Storer:       storer{s},
		Events:       importEvents{s},
		InboxMinFree: s.cfg.Get().Settings.Cache.InboxMinFreeBytes,
		FreeBytes:    s.opt.FreeBytes,
		TempDir:      s.srv.TempDir,
		OnCommitted:  func(assetID int64) { s.schedulePreviewsForLibrary(libID, assetID) },
	})
}

// openSession opens the storage side of the library, if one exists: the roots, the engine (its
// Start runs the recovery), the ingester and the root monitors; then it publishes a `root`
// event per role. With resume, interrupted imports are started again as import jobs. Unfinished
// batches always get a storage_apply job that follows them. The caller holds opMu.
func (s *Service) openSession(resume bool) error {
	var cat *catalog.Catalog
	err := s.lib.Use(func(c *catalog.Catalog) error { cat = c; return nil })
	if errors.Is(err, server.ErrNoLibrary) {
		s.publishRoots(nil)
		return nil
	}
	if err != nil {
		return err
	}
	f := s.cfg.Get()
	sessCtx, sessCancel := context.WithCancel(s.ctx)
	ss := &session{
		id:          s.lib.ID(),
		cat:         cat,
		vols:        map[fsx.Role]fsx.Volume{},
		paths:       map[fsx.Role]string{},
		ctx:         sessCtx,
		cancel:      sessCancel,
		bgEnsureSem: make(chan struct{}, 1),
		stop:        make(chan struct{}),
	}
	for _, role := range fsx.Roles {
		p := f.Roots.Get(string(role))
		if p == "" {
			continue
		}
		rp, err := rootPath(p)
		if err != nil {
			s.logf("the %s root path %q in config.json is not usable: %v", role, p, err)
			continue
		}
		v, err := s.opt.OpenVolume(s.fsxConfig(rp, ss.id, role, f.Settings))
		if err != nil {
			s.logf("opening the %s root: %v", role, err)
			continue
		}
		ss.vols[role], ss.paths[role] = v, p
	}
	if err := s.initSessionPreviews(ss); err != nil {
		ss.closePreviews()
		return err
	}
	if w, p := ss.vols[fsx.RoleWorking], ss.vols[fsx.RolePicked]; w != nil && p != nil {
		ec := storage.Config{
			Catalog: cat, Cache: s.cache, Working: w, Picked: p, StateDir: s.state,
			Events: s.pub, Jobs: s.jm, Settings: s.engineSettings,
			AfterBatch: func(int64, storage.BatchSummary) { s.bk.AfterApply() },
			Logf:       s.log.Printf,
		}
		if s.opt.EngineConfig != nil {
			s.opt.EngineConfig(&ec)
		}
		eng, err := storage.New(ec)
		if err != nil {
			ss.closePreviews()
			return err
		}
		if err := eng.Start(s.ctx); err != nil {
			eng.Close()
			ss.closePreviews()
			return err
		}
		ss.eng = eng
	}
	ing, err := s.newIngester(ss)
	if err != nil {
		if ss.eng != nil {
			ss.eng.Close()
		}
		ss.closePreviews()
		return err
	}
	ss.ing = ing
	if ss.eng != nil && s.opt.Reconcile.Attach != nil {
		ss.detach = s.opt.Reconcile.Attach(s.env(ss))
	}
	for role, v := range ss.vols {
		ss.wg.Add(1)
		go s.monitor(ss, role, v)
	}
	s.mu.Lock()
	s.sess = ss
	if ss.eng != nil {
		close(s.ready)
	}
	s.mu.Unlock()
	s.publishRoots(ss)
	if ss.eng != nil {
		s.followBatches(ss)
	}
	if resume {
		s.resumeImports(ss)
	}
	s.api.PlanChanged()
	return nil
}

// closeSession stops the root monitors and the engine of the current session (the engine stops
// between steps; Start of the next session resumes). The caller holds opMu.
func (s *Service) closeSession() {
	s.mu.Lock()
	ss := s.sess
	s.sess = nil
	if ss != nil && ss.eng != nil {
		s.ready = make(chan struct{})
	}
	s.mu.Unlock()
	if ss == nil {
		return
	}
	ss.closePreviews()
	close(ss.stop)
	ss.wg.Wait()
	if ss.detach != nil {
		ss.detach()
	}
	if ss.eng != nil {
		if err := ss.eng.Close(); err != nil {
			s.logf("closing the engine: %v", err)
		}
	}
}

// reopen closes and opens the session (roots or root settings changed). The caller holds opMu.
func (s *Service) reopen() error {
	s.closeSession()
	return s.openSession(false)
}

// monitor publishes a `root` event whenever a root's state changes, and checks the marker of
// every root at RootPoll, so a root unmounted while idle shows offline and one that is back
// shows online (fsx caches the marker for MarkerTTL, so this costs one small read at most).
func (s *Service) monitor(ss *session, role fsx.Role, v fsx.Volume) {
	defer ss.wg.Done()
	ch, stop := v.Watch()
	defer stop()
	last := v.State()
	t := time.NewTicker(s.opt.RootPoll)
	defer t.Stop()
	for {
		select {
		case <-ss.stop:
			return
		case st := <-ch:
			if st.Status != last.Status || st.Reason != last.Reason {
				last = st
				s.pub.Publish(events.Root(rootEvent(string(role), ss.paths[role], st)))
				if role == fsx.RoleWorking || role == fsx.RolePicked {
					s.api.PlanChanged()
				}
			}
		case <-t.C:
			_ = v.Online()
		}
	}
}

// rootEvent is the `root` event of a root (docs/API.md 2 and 8.1).
func rootEvent(role, path string, st fsx.State) events.RootData {
	d := events.RootData{Role: role, State: "unset", Since: events.UTC(st.Since)}
	if path != "" {
		p := path
		d.Path = &p
		d.State = string(st.Status)
		if st.Reason != "" {
			r := st.Reason
			d.Error = &r
		}
	}
	return d
}

// publishRoots sends a `root` event for each role (after the session changed).
func (s *Service) publishRoots(ss *session) {
	f := s.cfg.Get()
	for _, role := range fsx.Roles {
		var st fsx.State
		path := ""
		if ss != nil && ss.vols[role] != nil {
			_ = ss.vols[role].Online()
			st, path = ss.vols[role].State(), ss.paths[role]
		} else if p := f.Roots.Get(string(role)); p != "" {
			path = p
			st.Since = s.started
			if rp, err := rootPath(p); err == nil {
				ins, ierr := fsx.InspectRoot(rp, role)
				st.Status = ins.Status
				st.Reason = ins.Reason
				if st.Reason == "" && ierr != nil {
					st.Reason = ierr.Error()
				}
			} else {
				st.Status = fsx.StatusOffline
				st.Reason = err.Error()
			}
		} else {
			st.Since = s.started
		}
		s.pub.Publish(events.Root(rootEvent(string(role), path, st)))
	}
}

// followBatches starts a storage_apply job for every batch that is not closed (the daemon died
// or the engine was restarted while it ran), one after the other: the engine resumes their
// operations by itself, the job shows the progress (docs/API.md 2.3: resumable work continues
// as a new job).
func (s *Service) followBatches(ss *session) {
	bs, err := ss.eng.ListBatches(s.ctx, 1000)
	if err != nil {
		s.logf("listing batches: %v", err)
		return
	}
	var open []int64
	for i := len(bs) - 1; i >= 0; i-- {
		if bs[i].FinishedAt == nil {
			open = append(open, bs[i].ID)
		}
	}
	if len(open) == 0 {
		return
	}
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		for _, id := range open {
			eng := ss.eng
			s.startExclusive(jobs.KindStorageApply, jobs.Refs{"batch_id": id}, func(ctx context.Context, t *jobs.Task) (any, error) {
				t.SetUnit(jobs.UnitFiles)
				t.Infof("following batch %d, left unfinished when the daemon or the engine stopped", id)
				return eng.RunBatch(ctx, id, t)
			})
		}
	}()
}

// resumeImports starts an import job for each import that has not finished (docs/API.md 7: it
// resumes as a new job with the same import_id), one after the other.
func (s *Service) resumeImports(ss *session) {
	ids, err := ss.ing.Pending(s.ctx)
	if err != nil {
		s.logf("listing interrupted imports: %v", err)
		return
	}
	if len(ids) == 0 {
		return
	}
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		for _, id := range ids {
			s.startExclusive(jobs.KindImport, jobs.Refs{"import_id": id}, s.importJob(id, true))
		}
	}()
}

// startExclusive starts a job of an exclusive kind as soon as no other job of the kind runs,
// and waits for it to end. It gives up at shutdown.
func (s *Service) startExclusive(kind jobs.Kind, refs jobs.Refs, fn jobs.Func) {
	for {
		j, err := s.jm.StartWith(kind, refs, fn)
		var re *jobs.RunningError
		switch {
		case err == nil:
			if _, err := s.jm.Wait(s.ctx, j.ID); err != nil {
				return
			}
			return
		case errors.As(err, &re):
			if _, err := s.jm.Wait(s.ctx, re.JobID); err != nil {
				return
			}
		default:
			if !errors.Is(err, jobs.ErrClosed) {
				s.logf("starting a %s job: %v", kind, err)
			}
			return
		}
	}
}

// importEvents passes ingest's events on and keeps track of imports waiting at the inbox
// high-water mark: a change sends a `cache` event (inbox.paused), which is what the UI reads.
type importEvents struct{ s *Service }

func (ie importEvents) Publish(e events.Event) {
	ie.s.pub.Publish(e)
	d, ok := e.Data.(events.ImportData)
	if e.Name != events.NameImport || !ok {
		return
	}
	paused := d.InboxPaused && d.Phase != "done"
	ie.s.mu.Lock()
	was := ie.s.paused[d.ImportID]
	if paused {
		ie.s.paused[d.ImportID] = true
	} else {
		delete(ie.s.paused, d.ImportID)
	}
	ie.s.mu.Unlock()
	if was != paused {
		ie.s.publishCache()
	}
}

// inboxPaused reports whether an import waits at the inbox high-water mark.
func (s *Service) inboxPaused() bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	return len(s.paused) > 0
}
