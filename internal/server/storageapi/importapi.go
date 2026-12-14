package storageapi

import (
	"context"
	"errors"
	"fmt"
	"io/fs"
	"net/http"
	"strconv"
	"strings"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/ingest"
	"okphotos/internal/jobs"
	"okphotos/internal/server"
)

// scanEntry is a scan the daemon keeps (docs/API.md 7: for an hour after it finished, or until
// it is imported).
type scanEntry struct {
	id    string
	scan  *ingest.Scan
	ing   *ingest.Ingester
	jobID string
	ended time.Time // zero while the scan runs
}

func (s *Service) scanByID(id string) (*scanEntry, *server.HTTPError) {
	s.mu.Lock()
	defer s.mu.Unlock()
	e := s.scans[id]
	if e == nil || !e.ended.IsZero() && time.Since(e.ended) > s.opt.ScanTTL {
		return nil, server.NewError(http.StatusNotFound, "scan_not_found", "unknown or expired scan "+id)
	}
	return e, nil
}

// scanJanitor drops expired scans.
func (s *Service) scanJanitor() {
	defer s.wg.Done()
	t := time.NewTicker(time.Minute)
	defer t.Stop()
	for {
		select {
		case <-s.ctx.Done():
			return
		case <-t.C:
		}
		s.mu.Lock()
		for id, e := range s.scans {
			if !e.ended.IsZero() && time.Since(e.ended) > s.opt.ScanTTL {
				delete(s.scans, id)
			}
		}
		s.mu.Unlock()
	}
}

// dropScans forgets every scan and cancels the running ones (a restore replaces the library
// they were made against).
func (s *Service) dropScans() {
	s.mu.Lock()
	var running []string
	for _, e := range s.scans {
		if e.ended.IsZero() {
			running = append(running, e.jobID)
		}
	}
	s.scans = map[string]*scanEntry{}
	s.mu.Unlock()
	for _, id := range running {
		_, _ = s.jm.Cancel(id)
	}
}

// GET /api/import/sources (docs/API.md 7). Without a library there are no recent imports.
func (s *Service) getImportSources(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var srcs []ingest.Source
	var err error
	if sess := s.current(); sess != nil {
		srcs, err = sess.ing.Sources(r.Context())
	} else {
		roots := map[fsx.Role]fsx.RootPath{}
		f := s.cfg.Get()
		for _, role := range fsx.Roles {
			if p := f.Roots.Get(string(role)); p != "" {
				if rp, err := rootPath(p); err == nil {
					roots[role] = rp
				}
			}
		}
		srcs, err = ingest.SystemSources(roots)
	}
	if err != nil {
		s.fail(w, r, err)
		return
	}
	if srcs == nil {
		srcs = []ingest.Source{}
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"sources": srcs})
}

// sourceError maps ingest.CheckSource errors (docs/API.md 7, POST /api/import/scan).
func sourceError(err error) *server.HTTPError {
	var se *ingest.SourceError
	switch {
	case errors.Is(err, ingest.ErrNotAbsolute):
		return server.BadRequest("source", "source must be an absolute, clean path")
	case errors.Is(err, ingest.ErrNotDir):
		return server.NewError(http.StatusBadRequest, "fs_not_dir", "source is not a directory")
	case errors.Is(err, ingest.ErrSourceInLocal):
		return server.NewError(http.StatusConflict, "source_in_state", "source is inside STATE, CACHE, the backup root or the previews root")
	case errors.As(err, &se) && errors.Is(err, fs.ErrNotExist):
		return server.NewError(http.StatusNotFound, "fs_not_found", "source does not exist")
	case errors.As(err, &se):
		return server.NewError(http.StatusForbidden, "fs_denied", "source cannot be read: "+se.Err.Error())
	}
	return nil
}

// POST /api/import/scan {source, dest_folder} → 202 {scan_id, job_id} (job kind import_scan).
func (s *Service) postImportScan(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		Source     *string `json:"source"`
		DestFolder *string `json:"dest_folder"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.Source == nil {
		server.WriteError(w, server.BadRequest("source", "source is required"))
		return
	}
	dest := ""
	if req.DestFolder != nil {
		dest = *req.DestFolder
	}
	sess, herr := s.need()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	scan, err := sess.ing.NewScan(ingest.ScanRequest{Source: *req.Source, DestFolder: dest, Hash: ingest.HashAuto})
	if err != nil {
		if herr := sourceError(err); herr != nil {
			server.WriteError(w, herr)
			return
		}
		s.fail(w, r, err)
		return
	}
	s.mu.Lock()
	s.scanSeq++
	id := fmt.Sprintf("sc_%04d", s.scanSeq)
	scan.ID = id
	e := &scanEntry{id: id, scan: scan, ing: sess.ing}
	s.scans[id] = e
	s.mu.Unlock()
	ing := sess.ing
	job, herr := s.startJob(jobs.KindImportScan, jobs.Refs{"scan_id": id}, func(ctx context.Context, t *jobs.Task) (any, error) {
		err := ing.RunScan(ctx, scan, ingest.HashAuto, t)
		s.mu.Lock()
		e.ended = time.Now()
		s.mu.Unlock()
		obj := s.scanObject(e)
		if err != nil {
			return obj, err
		}
		sum := obj["counts"].(ingest.Counts)
		t.Infof("scan of %s: %d files, %d new, %d duplicates, %d damaged, %d collisions, %d ignored",
			scan.Source, sum.Total, sum.New, sum.Duplicate, sum.Damaged, sum.Collision, obj["ignored"])
		return obj, nil
	})
	if herr != nil {
		s.mu.Lock()
		delete(s.scans, id)
		s.mu.Unlock()
		server.WriteError(w, herr)
		return
	}
	s.mu.Lock()
	e.jobID = job.ID
	s.mu.Unlock()
	server.WriteJobStarted(w, job, map[string]any{"scan_id": id})
}

// startJob starts a job with refs and maps the manager's refusals (409 job_running, 503).
func (s *Service) startJob(kind jobs.Kind, refs jobs.Refs, fn jobs.Func) (jobs.Job, *server.HTTPError) {
	j, err := s.jm.StartWith(kind, refs, fn)
	if err != nil {
		return jobs.Job{}, server.JobStartError(err)
	}
	return j, nil
}

// scanObject is the body of GET /api/import/scan/{scan_id}.
func (s *Service) scanObject(e *scanEntry) map[string]any {
	sn := e.scan.Snapshot()
	sum := sn.Summary()
	var inRoot any
	if e.scan.InRoot != nil {
		inRoot = inRootJSON{Role: e.scan.InRoot.Role, Folder: e.scan.InRoot.Folder}
	}
	folders := sum.Folders
	if folders == nil {
		folders = []ingest.FolderSummary{}
	}
	obj := map[string]any{
		"scan_id":     e.id,
		"state":       sn.State,
		"source":      e.scan.Source,
		"dest_folder": e.scan.DestFolder,
		"in_root":     inRoot,
		"counts":      sum.Counts,
		"ignored":     sum.Ignored,
		"bytes":       map[string]int64{"total": sum.Bytes.Total, "to_import": sum.Bytes.ToImport},
		"folders":     folders,
	}
	if sp, err := e.ing.Space(sum.Bytes.ToImport); err == nil {
		obj["space"] = sp
	} else {
		obj["space"] = ingest.Space{}
	}
	return obj
}

// GET /api/import/scan/{scan_id}
func (s *Service) getImportScan(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	e, herr := s.scanByID(p["scan_id"])
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	server.WriteJSON(w, http.StatusOK, s.scanObject(e))
}

type scanItem struct {
	Index       int       `json:"index"`
	Rel         string    `json:"rel"`
	Name        string    `json:"name"`
	Size        int64     `json:"size"`
	MTime       time.Time `json:"mtime"`
	Kind        string    `json:"kind"`
	Status      string    `json:"status"`
	Damaged     *string   `json:"damaged"`
	DuplicateOf *int64    `json:"duplicate_of"`
	DestName    string    `json:"dest_name"`
	Import      bool      `json:"import"`
	Preview     bool      `json:"preview"`
}

var scanStatuses = []string{string(ingest.StatusNew), string(ingest.StatusDuplicate), string(ingest.StatusCollision), string(ingest.StatusDamaged)}

// GET /api/import/scan/{scan_id}/items?status=&folder=&after=&limit= → the files in rel order.
// While the scan runs the list only grows at its end.
func (s *Service) getImportScanItems(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r, "status", "folder", "after", "limit"); herr != nil {
		server.WriteError(w, herr)
		return
	}
	statuses, herr := server.QueryList(r, "status", scanStatuses)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	limit, herr := server.QueryInt(r, "limit", 200, 1, 1000)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	q := r.URL.Query()
	if len(q["folder"]) > 1 || len(q["after"]) > 1 {
		server.WriteError(w, server.BadRequest("folder", "folder and after may be given once"))
		return
	}
	_, byFolder := q["folder"]
	folder := q.Get("folder")
	start := 0
	if a := q.Get("after"); a != "" {
		n, err := strconv.Atoi(strings.TrimPrefix(a, "i"))
		if err != nil || n < 0 || !strings.HasPrefix(a, "i") {
			server.WriteError(w, server.BadRequest("after", "after must be a cursor from a previous page"))
			return
		}
		start = n
	}
	e, herr := s.scanByID(p["scan_id"])
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	want := map[string]bool{}
	for _, st := range statuses {
		want[st] = true
	}
	items := e.scan.Snapshot().Items
	out := []scanItem{}
	var next any
	for i := start; i < len(items); i++ {
		it := &items[i]
		if len(want) > 0 && !want[string(it.Status)] {
			continue
		}
		if byFolder {
			dir := ""
			if k := strings.LastIndexByte(it.Rel, '/'); k >= 0 {
				dir = it.Rel[:k]
			}
			if dir != folder {
				continue
			}
		}
		if len(out) == limit {
			next = "i" + strconv.Itoa(i)
			break
		}
		si := scanItem{Index: it.Index, Rel: it.Rel, Name: it.Name, Size: it.Size, MTime: it.MTime.UTC(), Kind: it.Kind(),
			Status: string(it.Status), DestName: it.DestName, Import: it.Import, Preview: it.Preview}
		if it.Damaged != "" {
			d := it.Damaged
			si.Damaged = &d
		}
		if it.DuplicateOf != 0 {
			d := it.DuplicateOf
			si.DuplicateOf = &d
		}
		out = append(out, si)
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"items": out, "next": next})
}

// GET /img/scan/{scan_id}/{index} → image/jpeg thumbnail of a scanned file.
func (s *Service) getScanThumb(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	e, herr := s.scanByID(p["scan_id"])
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	noPreview := server.NewError(http.StatusNotFound, "no_preview", "no preview for this file")
	idx, err := strconv.Atoi(p["index"])
	if err != nil || idx < 0 {
		server.WriteError(w, noPreview)
		return
	}
	b, err := e.ing.ScanThumbnail(r.Context(), e.scan, idx)
	if err != nil {
		if !errors.Is(err, ingest.ErrNoPreview) && r.Context().Err() == nil {
			s.logf("scan thumbnail %s/%d: %v", e.id, idx, err)
		}
		server.WriteError(w, noPreview)
		return
	}
	w.Header().Set("Content-Type", "image/jpeg")
	w.Header().Set("Content-Length", strconv.Itoa(len(b)))
	w.WriteHeader(http.StatusOK)
	if r.Method != http.MethodHead {
		_, _ = w.Write(b)
	}
}

// POST /api/import {scan_id, exclude} → 202 {job_id, import_id} (job kind import).
func (s *Service) postImport(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		ScanID  *string   `json:"scan_id"`
		Exclude *[]string `json:"exclude"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.ScanID == nil {
		server.WriteError(w, server.BadRequest("scan_id", "scan_id is required"))
		return
	}
	var exclude []string
	if req.Exclude != nil {
		exclude = *req.Exclude
	}
	sess, herr := s.need()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	e, herr := s.scanByID(*req.ScanID)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	if e.scan.State() != ingest.ScanDone {
		server.WriteError(w, server.NewError(http.StatusConflict, "scan_not_ready", "the scan has not finished"))
		return
	}
	s.importMu.Lock()
	defer s.importMu.Unlock()
	if j, ok := s.jm.Running(jobs.KindImport); ok {
		server.WriteError(w, server.NewError(http.StatusConflict, "job_running", "an import job is already running").With("job_id", j.ID))
		return
	}
	id, err := sess.ing.Prepare(r.Context(), e.scan, exclude)
	if err != nil {
		if errors.Is(err, ingest.ErrScanNotReady) {
			server.WriteError(w, server.NewError(http.StatusConflict, "scan_not_ready", "the scan has not finished"))
			return
		}
		var pe *catalog.ParamError
		if errors.As(err, &pe) {
			server.WriteError(w, server.BadRequest(pe.Param, pe.Message))
			return
		}
		s.fail(w, r, err)
		return
	}
	job, herr := s.startJob(jobs.KindImport, jobs.Refs{"import_id": id, "scan_id": e.id}, s.importJob(id, false))
	if herr != nil {
		// The import is recorded: it resumes with the next start of the daemon.
		server.WriteError(w, herr)
		return
	}
	s.mu.Lock()
	delete(s.scans, e.id) // docs/API.md 7: a scan is kept until it is imported
	s.mu.Unlock()
	server.WriteJobStarted(w, job, map[string]any{"import_id": id})
}

// importJob is the body of an import job: Run (which also resumes an interrupted import).
// Cancelling the job ends the import for good (docs/API.md 7): files not copied yet are left
// out, the files already in the inbox are catalogued and stored, and the job ends cancelled
// with the partial result. A daemon shutdown is not a cancel: the import stays resumable and
// continues as a new job at the next start.
func (s *Service) importJob(id string, resumed bool) jobs.Func {
	return func(ctx context.Context, t *jobs.Task) (any, error) {
		defer s.clearPaused(id)
		sess, err := s.waitSession(ctx)
		if err != nil {
			return nil, err
		}
		ing := sess.ing
		if resumed {
			t.Infof("import %s: resuming after a restart", id)
		}
		res, err := ing.Run(ctx, id, t)
		if err == nil || ctx.Err() == nil {
			return resultOrNil(res), err
		}
		if errors.Is(context.Cause(ctx), jobs.ErrShutdown) {
			return resultOrNil(res), err
		}
		t.Infof("import %s cancelled: files not copied yet are left out; files already in the inbox are finished", id)
		res, cerr := ing.Cancel(s.ctx, id, t)
		if cerr != nil {
			return resultOrNil(res), cerr
		}
		return resultOrNil(res), ctx.Err()
	}
}

func resultOrNil(r *ingest.Result) any {
	if r == nil {
		return nil
	}
	return r
}

// waitSession returns the current session, waiting while one is being reopened.
func (s *Service) waitSession(ctx context.Context) (*session, error) {
	if _, err := s.waitEngine(ctx); err != nil {
		if sess := s.current(); sess != nil {
			return sess, nil
		}
		return nil, err
	}
	if sess := s.current(); sess != nil {
		return sess, nil
	}
	return nil, errorf("unavailable", "the library is being reopened")
}

func (s *Service) clearPaused(id string) {
	s.mu.Lock()
	was := s.paused[id]
	delete(s.paused, id)
	s.mu.Unlock()
	if was {
		s.publishCache()
	}
}

// POST /api/import/in-place {folder, tier} → 202 {job_id} (job kind import_in_place; WP-B7).
func (s *Service) postImportInPlace(w http.ResponseWriter, r *http.Request, _ server.Params) {
	ip := s.opt.Reconcile.InPlace
	if ip == nil {
		server.WriteError(w, notImplementedB7())
		return
	}
	var req struct {
		Folder *string `json:"folder"`
		Tier   *string `json:"tier"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.Folder == nil {
		server.WriteError(w, server.BadRequest("folder", "folder is required"))
		return
	}
	if err := validFolder(*req.Folder); err != nil {
		server.WriteError(w, server.BadRequest("folder", err.Error()))
		return
	}
	roles := []fsx.Role{fsx.RoleWorking, fsx.RolePicked}
	if req.Tier != nil {
		switch fsx.Role(*req.Tier) {
		case fsx.RoleWorking, fsx.RolePicked:
			roles = []fsx.Role{fsx.Role(*req.Tier)}
		default:
			server.WriteError(w, server.BadRequest("tier", "tier must be working, picked or null"))
			return
		}
	}
	sess, herr := s.needEngine()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	for _, role := range roles {
		if v := sess.vols[role]; v == nil || v.Online() != nil {
			server.WriteError(w, rootOffline(string(role)))
			return
		}
	}
	env := s.env(sess)
	in := InPlaceRequest{Folder: *req.Folder, Roles: roles}
	job, herr := s.startJob(jobs.KindImportInPlace, nil, func(ctx context.Context, t *jobs.Task) (any, error) {
		return ip.AddInPlace(ctx, env, in, t)
	})
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	server.WriteJobStarted(w, job, nil)
}

// validFolder checks a library folder path (docs/API.md 1.6); "" is the top level.
func validFolder(p string) error {
	if p == "" {
		return nil
	}
	if strings.HasPrefix(p, "/") || strings.HasSuffix(p, "/") {
		return errors.New("folder must be a relative path without a leading or trailing '/'")
	}
	for _, seg := range strings.Split(p, "/") {
		if seg == "" || seg == "." || seg == ".." {
			return fmt.Errorf("folder has an invalid segment %q", seg)
		}
	}
	return nil
}
