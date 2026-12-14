package storageapi

import (
	"context"
	"errors"
	"net/http"
	"sync"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/develop"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server"
	"okphotos/internal/server/libraryapi"
	"okphotos/internal/sharedpreview"
	"okphotos/internal/sqlite"
)

const (
	// previewBuildPageSize bounds each short catalog read during Build Missing Previews.
	previewBuildPageSize = 128
	// previewBuildMaxErrors caps the detailed failure entries embedded in the job result.
	previewBuildMaxErrors = 100
	// foregroundYieldCap bounds how long background preview work yields to an active browsing
	// request so a slow foreground request can never deadlock background progress.
	foregroundYieldCap = 250 * time.Millisecond
)

// SetRenditionFallback installs the original-backed fallback renderer (develop.Renditions when
// the core supports real bases; nil removes it). Must be safe to call before Serve.
func (s *Service) SetRenditionFallback(r libraryapi.Renditions) {
	s.fbMu.Lock()
	s.fallback = r
	s.fbMu.Unlock()
}

func (s *Service) getRenditionFallback() libraryapi.Renditions {
	s.fbMu.Lock()
	defer s.fbMu.Unlock()
	return s.fallback
}

// Renditions returns the libraryapi.Renditions adapter backed by the current session's
// sharedpreview.Engine when a previews root is configured, or the fallback directly when unset.
func (s *Service) Renditions() libraryapi.Renditions {
	return serviceRenditions{s: s}
}

// ClosePreviews stops background shared-preview work for the active session. Safe to call
// before develop.Module.Close during daemon shutdown; closeSession also calls it on swaps.
func (s *Service) ClosePreviews() {
	if ss := s.current(); ss != nil {
		ss.closePreviews()
	}
}

// SchedulePreviews enqueues non-blocking async shared-preview publication (both sizes) for
// asset IDs belonging to the currently open library. No-op when no previews root is configured.
func (s *Service) SchedulePreviews(ids ...int64) {
	if len(ids) == 0 {
		return
	}
	libID := s.lib.ID()
	if libID == "" {
		return
	}
	s.schedulePreviewsForLibrary(libID, ids...)
}

func (s *Service) schedulePreviewsForLibrary(libID string, ids ...int64) {
	if libID == "" || len(ids) == 0 {
		return
	}
	sess := s.current()
	if sess == nil || sess.id != libID || sess.publisher == nil {
		return
	}
	sess.publisher.enqueue(ids...)
}

// ---- foreground browsing priority -----------------------------------------------------------

func (s *Service) beginForeground() {
	s.fgMu.Lock()
	if s.fgActive == 0 {
		s.fgIdle = make(chan struct{})
	}
	s.fgActive++
	s.fgMu.Unlock()
}

func (s *Service) endForeground() {
	s.fgMu.Lock()
	s.fgActive--
	if s.fgActive == 0 && s.fgIdle != nil {
		close(s.fgIdle)
		s.fgIdle = nil
	}
	s.fgMu.Unlock()
}

func (s *Service) waitForegroundIdle(ctx context.Context, maxWait time.Duration) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	s.fgMu.Lock()
	ch := s.fgIdle
	s.fgMu.Unlock()
	if ch == nil {
		return nil
	}
	if maxWait <= 0 {
		select {
		case <-ch:
			return ctx.Err()
		case <-ctx.Done():
			return ctx.Err()
		}
	}
	t := time.NewTimer(maxWait)
	defer t.Stop()
	select {
	case <-ch:
		return ctx.Err()
	case <-t.C:
		return ctx.Err()
	case <-ctx.Done():
		return ctx.Err()
	}
}

// ---- libraryapi.Renditions adapter ----------------------------------------------------------

type fallbackAdapter struct {
	s *Service
}

func (f fallbackAdapter) Render(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error) {
	fb := f.s.getRenditionFallback()
	if fb == nil {
		return nil, sharedpreview.ErrNoFallback
	}
	return fb.Render(ctx, kind, a)
}

func (f fallbackAdapter) Embedded(ctx context.Context, a catalog.Asset) (*cache.Handle, error) {
	fb := f.s.getRenditionFallback()
	if fb == nil {
		return nil, sharedpreview.ErrNoFallback
	}
	return fb.Embedded(ctx, a)
}

type serviceRenditions struct {
	s *Service
}

func (r serviceRenditions) Render(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error) {
	what := "thumbnail"
	if kind == cache.Previews {
		what = "preview"
	}
	r.s.beginForeground()
	defer r.s.endForeground()

	if sess := r.s.current(); sess != nil && sess.preview != nil && sess.vols[fsx.RolePreviews] != nil {
		h, err := sess.preview.Render(ctx, kind, a)
		if err == nil {
			return h, nil
		}
		return nil, mapSharedRenderErr(err, a, what)
	}
	fb := r.s.getRenditionFallback()
	if fb == nil {
		return nil, unavailableAsset(a, what)
	}
	return fb.Render(ctx, kind, a)
}

func (r serviceRenditions) Embedded(ctx context.Context, a catalog.Asset) (*cache.Handle, error) {
	fb := r.s.getRenditionFallback()
	if fb == nil {
		return nil, unavailableAsset(a, "embedded JPEG")
	}
	if sess := r.s.current(); sess != nil && sess.preview != nil && sess.vols[fsx.RolePreviews] != nil {
		h, err := sess.preview.Embedded(ctx, a)
		if err == nil {
			return h, nil
		}
		if errors.Is(err, sharedpreview.ErrClosed) || errors.Is(err, sharedpreview.ErrNoFallback) {
			return nil, unavailableAsset(a, "embedded JPEG")
		}
		return nil, err
	}
	return fb.Embedded(ctx, a)
}

func mapSharedRenderErr(err error, a catalog.Asset, what string) error {
	if errors.Is(err, sharedpreview.ErrNoFallback) || errors.Is(err, sharedpreview.ErrClosed) {
		return unavailableAsset(a, what)
	}
	var fe *fsx.Error
	if errors.As(err, &fe) && fe.Role == fsx.RolePreviews && fsx.Classify(err) == fsx.ClassOffline {
		return server.NewError(http.StatusServiceUnavailable, "unavailable",
			"the "+what+" is not in the cache and the previews root is offline").With("root", string(fsx.RolePreviews))
	}
	return err
}

func unavailableAsset(a catalog.Asset, what string) *server.HTTPError {
	var root any
	if a.Tier != "" {
		root = a.Tier
	}
	return server.NewError(http.StatusServiceUnavailable, "unavailable",
		"the "+what+" is not in the cache and cannot be produced now").With("root", root)
}

// ---- per-session engine and async publisher -------------------------------------------------

func (s *Service) initSessionPreviews(ss *session) error {
	previewVol := ss.vols[fsx.RolePreviews]
	cat := ss.cat
	cfg := sharedpreview.Config{
		Cache:                  s.cache,
		Fallback:               fallbackAdapter{s: s},
		Volume:                 func() fsx.Volume { return previewVol },
		Lookup:                 func(ctx context.Context, id int64) (catalog.Asset, error) { return cat.Asset(ctx, id) },
		FetchBatch:             fsx.FetchBatch,
		ReplacePreview:         fsx.ReplacePreview,
		Logf:                   s.log.Printf,
		PublishWorkers:         1,
		MaxOriginalConcurrency: sharedpreview.DefaultMaxOriginalConcurrency,
	}
	if s.opt.PreviewEngineConfig != nil {
		s.opt.PreviewEngineConfig(&cfg)
	}
	eng, err := sharedpreview.New(ss.ctx, cfg)
	if err != nil {
		return err
	}
	ss.preview = eng
	if previewVol != nil {
		pub := newPreviewPublisher(s, ss, previewVol)
		ss.publisher = pub
		ss.bgWG.Add(1)
		go pub.run()
	}
	return nil
}

func (ss *session) trackTask() (func(), bool) {
	ss.bgMu.Lock()
	if ss.bgClosing {
		ss.bgMu.Unlock()
		return nil, false
	}
	ss.bgWG.Add(1)
	ss.bgMu.Unlock()
	return ss.bgWG.Done, true
}

func (ss *session) closePreviews() {
	ss.bgMu.Lock()
	ss.bgClosing = true
	ss.bgMu.Unlock()
	if ss.publisher != nil {
		ss.publisher.close()
	}
	if ss.cancel != nil {
		ss.cancel()
	}
	ss.bgWG.Wait()
	if ss.preview != nil {
		_ = ss.preview.Close()
	}
}

// previewPublisher drains a session-local deduplicated queue of asset IDs into
// sharedpreview.Engine.Ensure so large imports and bulk edits never drop work on bounded-queue
// overflow, while sharing a single background slot and yielding to active browsing.
type previewPublisher struct {
	svc  *Service
	sess *session
	vol  fsx.Volume

	mu          sync.Mutex
	closed      bool
	queued      map[int64]struct{}
	order       []int64
	head        int
	wake        chan struct{}
	loggedOffln bool
}

func newPreviewPublisher(svc *Service, sess *session, vol fsx.Volume) *previewPublisher {
	return &previewPublisher{
		svc:    svc,
		sess:   sess,
		vol:    vol,
		queued: make(map[int64]struct{}),
		wake:   make(chan struct{}, 1),
	}
}

func (p *previewPublisher) enqueue(ids ...int64) {
	if len(ids) == 0 {
		return
	}
	p.mu.Lock()
	if p.closed || p.sess.ctx.Err() != nil {
		p.mu.Unlock()
		return
	}
	added := false
	for _, id := range ids {
		if id <= 0 {
			continue
		}
		if _, dup := p.queued[id]; dup {
			continue
		}
		p.queued[id] = struct{}{}
		p.order = append(p.order, id)
		added = true
	}
	p.mu.Unlock()
	if added {
		select {
		case p.wake <- struct{}{}:
		default:
		}
	}
}

func (p *previewPublisher) pop() (int64, bool) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.closed || p.head >= len(p.order) {
		return 0, false
	}
	id := p.order[p.head]
	p.order[p.head] = 0
	p.head++
	delete(p.queued, id)
	if p.head == len(p.order) {
		p.order = nil
		p.head = 0
	} else if p.head >= 1024 && p.head*2 >= len(p.order) {
		rem := make([]int64, len(p.order)-p.head)
		copy(rem, p.order[p.head:])
		p.order = rem
		p.head = 0
	}
	return id, true
}

func (p *previewPublisher) close() {
	p.mu.Lock()
	p.closed = true
	clear(p.queued)
	p.order = nil
	p.head = 0
	p.mu.Unlock()
	select {
	case p.wake <- struct{}{}:
	default:
	}
}

func (p *previewPublisher) run() {
	defer p.sess.bgWG.Done()
	ctx := p.sess.ctx
	for {
		if ctx.Err() != nil {
			return
		}
		id, ok := p.pop()
		if !ok {
			select {
			case <-ctx.Done():
				return
			case <-p.wake:
				continue
			}
		}
		if err := p.svc.waitForegroundIdle(ctx, foregroundYieldCap); err != nil {
			return
		}
		p.publishOne(ctx, id)
	}
}

func (p *previewPublisher) publishOne(ctx context.Context, id int64) {
	if ctx.Err() != nil {
		return
	}
	if err := p.vol.Online(); err != nil {
		p.mu.Lock()
		first := !p.loggedOffln
		p.loggedOffln = true
		p.mu.Unlock()
		if first && ctx.Err() == nil {
			p.svc.logf("shared preview publish skipped while previews root is offline: %v", err)
		}
		return
	}
	p.mu.Lock()
	p.loggedOffln = false
	p.mu.Unlock()

	a, err := p.sess.cat.Asset(ctx, id)
	if err != nil {
		var nf *catalog.NotFoundError
		if errors.As(err, &nf) || ctx.Err() != nil {
			return
		}
		p.svc.logf("shared preview publish lookup asset %d: %v", id, err)
		return
	}
	if a.TrashedAt != "" || !sharedpreview.Supported(a) {
		return
	}

	select {
	case p.sess.bgEnsureSem <- struct{}{}:
	case <-ctx.Done():
		return
	}
	err = p.sess.preview.Ensure(ctx, a)
	<-p.sess.bgEnsureSem

	if err != nil && ctx.Err() == nil && !errors.Is(err, sharedpreview.ErrClosed) {
		p.svc.logf("shared preview publish asset %d (%s rev %d): %v", a.ID, a.SHA()[:8], a.EditRev, err)
	}
}

// ---- HTTP handlers --------------------------------------------------------------------------

// POST /api/storage/previews/warm {"ids": [up to 64 asset ids]} → {"ok": true}.
// Invokes Engine.Warm synchronously with the cancellable request context (shared thumbnails
// only, never touches originals, cheap no-op when previews root is unset).
func (s *Service) postPreviewsWarm(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var req struct {
		IDs *[]int64 `json:"ids"`
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.IDs == nil {
		server.WriteError(w, server.BadRequest("ids", "ids is required"))
		return
	}
	ids := *req.IDs
	if len(ids) > sharedpreview.DefaultMaxWarmAssets {
		server.WriteError(w, server.BadRequest("ids", "ids must list at most 64 asset ids"))
		return
	}
	const maxJSONID = 1<<53 - 1
	dedup := make([]int64, 0, len(ids))
	seen := make(map[int64]struct{}, len(ids))
	for _, id := range ids {
		if id <= 0 || id > maxJSONID {
			server.WriteError(w, server.BadRequest("ids", "ids must contain positive integer ids"))
			return
		}
		if _, dup := seen[id]; !dup {
			seen[id] = struct{}{}
			dedup = append(dedup, id)
		}
	}
	sess, herr := s.need()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	if len(dedup) == 0 || sess.preview == nil || sess.vols[fsx.RolePreviews] == nil {
		server.WriteJSON(w, http.StatusOK, map[string]any{"ok": true})
		return
	}
	var assets []catalog.Asset
	err := s.lib.Use(func(c *catalog.Catalog) error {
		if c != sess.cat {
			return nil
		}
		var err error
		assets, err = c.AssetsByIDs(r.Context(), dedup)
		return err
	})
	if err != nil {
		s.fail(w, r, err)
		return
	}
	if len(assets) > 0 {
		s.beginForeground()
		sess.preview.Warm(r.Context(), assets)
		s.endForeground()
	}
	if r.Context().Err() != nil {
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"ok": true})
}

type previewBuildFailure struct {
	AssetID int64  `json:"asset_id"`
	Name    string `json:"name"`
	Error   string `json:"error"`
	Message string `json:"message"`
}

type previewBuildResult struct {
	Total     int64                 `json:"total"`
	Processed int64                 `json:"processed"`
	Ensured   int64                 `json:"ensured"`
	Skipped   int64                 `json:"skipped"`
	Failed    int64                 `json:"failed"`
	Errors    []previewBuildFailure `json:"errors,omitempty"`
}

// POST /api/storage/previews/build {} → 202 {"job_id": "..."} (job kind previews_build).
func (s *Service) postPreviewsBuild(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeEmptyBody(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	sess, herr := s.need()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	if j, ok := s.jm.Running(jobs.KindPreviewsBuild); ok {
		server.WriteError(w, server.NewError(http.StatusConflict, "job_running",
			"a previews_build job is already running").With("job_id", j.ID))
		return
	}
	vol := sess.vols[fsx.RolePreviews]
	if vol == nil || vol.Online() != nil || sess.preview == nil {
		server.WriteError(w, rootOffline(string(fsx.RolePreviews)))
		return
	}
	doneTask, ok := sess.trackTask()
	if !ok {
		server.WriteError(w, server.NewError(http.StatusServiceUnavailable, "unavailable",
			"the library is being reopened; try again"))
		return
	}
	job, herr := s.startJob(jobs.KindPreviewsBuild, nil, func(ctx context.Context, t *jobs.Task) (any, error) {
		defer doneTask()
		return s.runPreviewsBuild(ctx, sess, vol, t)
	})
	if herr != nil {
		doneTask()
		server.WriteError(w, herr)
		return
	}
	server.WriteJobStarted(w, job, nil)
}

const supportedAssetsWhere = `trashed_at IS NULL AND damaged = 0 AND ifnull(develop_reason, '') <> 'damaged' AND (kind IN ('raw', 'jpeg') OR (kind = 'other' AND develop_reason = 'tiff'))`

func (s *Service) runPreviewsBuild(jobCtx context.Context, sess *session, vol fsx.Volume, t *jobs.Task) (*previewBuildResult, error) {
	runCtx, cancel := context.WithCancel(jobCtx)
	stop := context.AfterFunc(sess.ctx, cancel)
	defer func() {
		stop()
		cancel()
	}()

	t.SetUnit(jobs.UnitAssets)
	var total int64
	if err := sess.cat.View(runCtx, func(conn *sqlite.Conn) error {
		var err error
		total, err = conn.QueryInt64("SELECT count(*) FROM assets WHERE " + supportedAssetsWhere)
		return err
	}); err != nil {
		return nil, buildCancelErr(jobCtx, sess.ctx, err)
	}

	res := &previewBuildResult{Total: total}
	t.Progress(0, total, "")
	if total == 0 {
		t.Infof("build missing previews: no supported assets")
		return res, nil
	}

	var afterID int64
	page := make([]int64, 0, previewBuildPageSize)
	for {
		if err := runCtx.Err(); err != nil {
			return res, buildCancelErr(jobCtx, sess.ctx, err)
		}
		page = page[:0]
		err := sess.cat.View(runCtx, func(conn *sqlite.Conn) error {
			rows := conn.Query("SELECT id FROM assets WHERE id > ? AND "+supportedAssetsWhere+" ORDER BY id ASC LIMIT ?",
				afterID, previewBuildPageSize)
			defer rows.Close()
			for rows.Next() {
				page = append(page, rows.Int64(0))
			}
			return rows.Err()
		})
		if err != nil {
			return res, buildCancelErr(jobCtx, sess.ctx, err)
		}
		if len(page) == 0 {
			break
		}
		afterID = page[len(page)-1]

		for _, id := range page {
			if err := runCtx.Err(); err != nil {
				return res, buildCancelErr(jobCtx, sess.ctx, err)
			}
			if err := s.waitForegroundIdle(runCtx, foregroundYieldCap); err != nil {
				return res, buildCancelErr(jobCtx, sess.ctx, err)
			}
			if err := vol.Online(); err != nil {
				t.Errorf("previews root offline: %v", err)
				return res, rootOffline(string(fsx.RolePreviews))
			}

			a, err := sess.cat.Asset(runCtx, id)
			if err != nil {
				var nf *catalog.NotFoundError
				if errors.As(err, &nf) {
					res.Skipped++
					res.Processed++
					t.Progress(res.Processed, max(res.Total, res.Processed), "")
					continue
				}
				if runCtx.Err() != nil {
					return res, buildCancelErr(jobCtx, sess.ctx, runCtx.Err())
				}
				res.Failed++
				res.Processed++
				code, msg := previewFailureOf(err)
				if len(res.Errors) < previewBuildMaxErrors {
					res.Errors = append(res.Errors, previewBuildFailure{AssetID: id, Error: code, Message: msg})
				}
				t.Warnf("asset %d: %s", id, msg)
				t.Progress(res.Processed, max(res.Total, res.Processed), "")
				continue
			}
			if a.TrashedAt != "" || !sharedpreview.Supported(a) {
				res.Skipped++
				res.Processed++
				t.Progress(res.Processed, max(res.Total, res.Processed), a.Name)
				continue
			}

			t.Progress(res.Processed, max(res.Total, res.Processed), a.Name)

			select {
			case sess.bgEnsureSem <- struct{}{}:
			case <-runCtx.Done():
				return res, buildCancelErr(jobCtx, sess.ctx, runCtx.Err())
			}
			err = sess.preview.Ensure(runCtx, a)
			<-sess.bgEnsureSem

			if runCtx.Err() != nil {
				return res, buildCancelErr(jobCtx, sess.ctx, runCtx.Err())
			}
			if err != nil {
				var fe *fsx.Error
				if (errors.As(err, &fe) && fe.Role == fsx.RolePreviews && fsx.Classify(err) == fsx.ClassOffline) || vol.Online() != nil {
					t.Errorf("previews root offline: %v", err)
					return res, rootOffline(string(fsx.RolePreviews))
				}
				res.Failed++
				res.Processed++
				code, msg := previewFailureOf(err)
				if len(res.Errors) < previewBuildMaxErrors {
					res.Errors = append(res.Errors, previewBuildFailure{AssetID: a.ID, Name: a.Name, Error: code, Message: msg})
				}
				t.Warnf("%s (asset %d): %s", a.Name, a.ID, msg)
				t.Progress(res.Processed, max(res.Total, res.Processed), a.Name)
				continue
			}
			res.Ensured++
			res.Processed++
			t.Progress(res.Processed, max(res.Total, res.Processed), a.Name)
		}
	}

	finalTotal := max(res.Total, res.Processed)
	t.Progress(res.Processed, finalTotal, "")
	t.Infof("build missing previews: %d processed, %d ensured, %d skipped, %d failed",
		res.Processed, res.Ensured, res.Skipped, res.Failed)
	return res, nil
}

func buildCancelErr(jobCtx, sessCtx context.Context, err error) error {
	if jobCtx.Err() != nil {
		return jobCtx.Err()
	}
	if sessCtx.Err() != nil {
		return server.NewError(http.StatusServiceUnavailable, "unavailable",
			"the previews root or library changed while building previews")
	}
	return err
}

func previewFailureOf(err error) (string, string) {
	var he *server.HTTPError
	if errors.As(err, &he) {
		return he.Code, he.Message
	}
	var ro *develop.RootOfflineError
	if errors.As(err, &ro) {
		return "root_offline", ro.Error()
	}
	if errors.Is(err, sharedpreview.ErrNoFallback) {
		return "unavailable", "fallback renderer is not configured"
	}
	if errors.Is(err, fsx.ErrNotExist) {
		return "source_missing", err.Error()
	}
	switch fsx.Classify(err) {
	case fsx.ClassOffline:
		return "root_offline", err.Error()
	case fsx.ClassRetryable:
		return "io_error", err.Error()
	}
	return "decode_failed", err.Error()
}
