package storageapi

import (
	"context"
	"errors"
	"net/http"

	"okphotos/internal/backup"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server"
	"okphotos/internal/server/config"
)

// GET /api/backup (docs/API.md 9): the catalog's record and the scheduler; no root I/O.
func (s *Service) getBackup(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if _, herr := s.need(); herr != nil {
		server.WriteError(w, herr)
		return
	}
	st, err := s.bk.Status(r.Context())
	if err != nil {
		s.fail(w, r, err)
		return
	}
	server.WriteJSON(w, http.StatusOK, st)
}

// POST /api/backup/run → 202 {job_id} (job kind backup).
func (s *Service) postBackupRun(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeEmptyBody(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if _, herr := s.need(); herr != nil {
		server.WriteError(w, herr)
		return
	}
	job, err := s.bk.RunNow()
	if err != nil {
		s.fail(w, r, err)
		return
	}
	server.WriteJobStarted(w, job, nil)
}

// backupRootFor resolves the backup root of a snapshots listing or a restore: the given path,
// or the configured root. With a library the root must belong to it.
func (s *Service) backupRootFor(path *string, param string) (fsx.Volume, *server.HTTPError) {
	libID := s.lib.ID()
	sess := s.current()
	var configured fsx.Volume
	if sess != nil {
		configured = sess.vols[fsx.RoleBackup]
	}
	if path == nil {
		if libID == "" {
			if configuredBackup := s.cfg.Get().Roots.Get("backup"); configuredBackup != "" {
				path = &configuredBackup
			} else {
				return nil, server.BadRequest(param, param+" is required when there is no library")
			}
		} else {
			if configured == nil {
				return nil, rootOffline("backup")
			}
			if err := configured.Online(); err != nil {
				return nil, rootOffline("backup")
			}
			return configured, nil
		}
	}
	p := *path
	if !fsx.ValidRootLocation(p) {
		return nil, server.BadRequest(param, param+" must be a clean absolute path or an okdisk://host/Share URI")
	}
	rp, err := rootPath(p)
	if err != nil {
		return nil, server.BadRequest(param, err.Error())
	}
	if configured != nil && configured.Path().Equal(rp) {
		if err := configured.Online(); err != nil {
			return nil, rootOffline("backup")
		}
		return configured, nil
	}
	v, err := backup.OpenRoot(rp, libID)
	if err != nil {
		var be *backup.Error
		if errors.As(err, &be) {
			status := codeStatus[be.Code]
			if status == 0 {
				status = http.StatusServiceUnavailable
			}
			e := server.NewError(status, be.Code, be.ErrorMessage())
			if be.Code == "root_offline" {
				e.With("root", "backup")
			}
			if be.Code == "marker_missing" || be.Code == "root_foreign" {
				e.With("roles", []string{"backup"})
			}
			return nil, e
		}
		return nil, server.NewError(http.StatusServiceUnavailable, "root_offline", err.Error()).With("root", "backup")
	}
	return v, nil
}

// GET /api/backup/snapshots?root=&validate= (docs/API.md 9): read from the backup root itself.
// With validate=1 each snapshot is checked read-only (hash, gzip, SQLite integrity, schema,
// library_id) using temporary var storage, and `latest` marks the newest valid snapshot.
func (s *Service) getSnapshots(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r, "root", "validate"); herr != nil {
		server.WriteError(w, herr)
		return
	}
	q := r.URL.Query()
	var root *string
	if v, ok := q["root"]; ok {
		if len(v) != 1 {
			server.WriteError(w, server.BadRequest("root", "root may be given once"))
			return
		}
		root = &v[0]
	}
	validate := false
	if v, ok := q["validate"]; ok {
		if len(v) != 1 {
			server.WriteError(w, server.BadRequest("validate", "validate may be given once"))
			return
		}
		switch v[0] {
		case "", "0":
		case "1":
			validate = true
		default:
			server.WriteError(w, server.BadRequest("validate", "validate must be 1 or 0"))
			return
		}
	}
	vol, herr := s.backupRootFor(root, "root")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	var (
		listing backup.RootListing
		err     error
	)
	if validate {
		listing, err = backup.ValidateRoot(r.Context(), vol, s.catalog(), s.srv.TempDir())
	} else {
		listing, err = backup.ListRoot(r.Context(), vol, s.catalog())
	}
	if err != nil {
		s.fail(w, r, err)
		return
	}
	server.WriteJSON(w, http.StatusOK, listing)
}

// catalogJobs are the job kinds that use the catalog for long: a restore waits for none of them
// and is refused while one runs.
var catalogJobs = []jobs.Kind{jobs.KindImport, jobs.KindImportInPlace, jobs.KindStorageApply, jobs.KindStorageVerify,
	jobs.KindPreviewsBuild, jobs.KindTrashEmpty, jobs.KindBackup, jobs.KindRestore, jobs.KindCatalogRebuild}

// POST /api/backup/restore {root, snapshot, replace, keep_settings} → 202 {job_id} (job kind restore).
func (s *Service) postRestore(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		Root         *string `json:"root"`
		Snapshot     *string `json:"snapshot"`
		Replace      *bool   `json:"replace"`
		KeepSettings *bool   `json:"keep_settings"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	replace := req.Replace != nil && *req.Replace
	keepSettings := true
	if req.KeepSettings != nil {
		keepSettings = *req.KeepSettings
	}
	if s.lib.ID() != "" && !replace {
		server.WriteError(w, server.NewError(http.StatusConflict, "library_exists",
			"a library exists; restore with \"replace\": true to replace its catalog"))
		return
	}
	snapshot := ""
	if req.Snapshot != nil {
		snapshot = *req.Snapshot
		if _, ok := backup.ParseSnapshotName(snapshot); !ok {
			server.WriteError(w, server.NewError(http.StatusNotFound, "snapshot_not_found", "no snapshot named "+snapshot))
			return
		}
	}
	vol, herr := s.backupRootFor(req.Root, "root")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	if snapshot != "" {
		listing, err := backup.ListRoot(r.Context(), vol, s.catalog())
		if err != nil {
			s.fail(w, r, err)
			return
		}
		found := false
		for _, sn := range listing.Snapshots {
			found = found || sn.Name == snapshot && sn.State != backup.StateMissing
		}
		if !found {
			server.WriteError(w, server.NewError(http.StatusNotFound, "snapshot_not_found", "the backup root holds no snapshot "+snapshot))
			return
		}
	}
	for _, k := range catalogJobs {
		if j, ok := s.jm.Running(k); ok {
			server.WriteError(w, server.NewError(http.StatusConflict, "job_running",
				"a "+string(k)+" job is running; a restore waits until it has ended").With("job_id", j.ID))
			return
		}
	}
	from := "" // the backup root path the owner named; "" for the configured one
	if req.Root != nil {
		from = *req.Root
	}
	hadBackupRoot := s.cfg.Get().Roots.Get("backup") != ""
	job, herr := s.startJob(jobs.KindRestore, nil, func(ctx context.Context, t *jobs.Task) (any, error) {
		return s.runRestore(ctx, t, from, hadBackupRoot, backup.RestoreRequest{
			Root: vol, Snapshot: snapshot, Replace: replace, KeepSettings: keepSettings,
		})
	})
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	server.WriteJobStarted(w, job, nil)
}

// restoreResult is the job result of a restore (docs/API.md 9).
type restoreResult struct {
	Snapshot    backup.Snapshot `json:"snapshot"`
	LibraryID   string          `json:"library_id"`
	Assets      int64           `json:"assets"`
	VerifyJobID *string         `json:"verify_job_id"`
}

// runRestore is the body of a restore job: B6's Restore with the hand-over below, then the new
// session on the restored catalog, the backup root it came from, and the quick verify.
func (s *Service) runRestore(ctx context.Context, t *jobs.Task, from string, hadBackupRoot bool, req backup.RestoreRequest) (any, error) {
	h := &handover{s: s, swapped: make(chan struct{}), attach: make(chan *catalog.Catalog, 1), replaced: make(chan error, 1)}
	res, err := s.bk.Restore(ctx, req, h, t)
	if !h.detached {
		return nil, err
	}
	// The session was closed by Detach: open the one of whatever catalog is installed now.
	defer s.opMu.Unlock()
	if err == nil {
		// Fill the backup root when it was not already configured (new install), or when the
		// caller explicitly chose to take settings from the snapshot.
		if from != "" && (!hadBackupRoot || !req.KeepSettings) {
			if _, cerr := s.cfg.Update(func(f *config.File) error {
				f.Roots.Set("backup", from)
				return nil
			}); cerr != nil {
				t.Warnf("keeping the backup root recorded in the snapshot: %v", cerr)
			}
		}
		if serr := s.lib.Use(func(c *catalog.Catalog) error { return s.syncCatalogConfig(ctx, c) }); serr != nil {
			t.Warnf("copying the root paths and settings into the restored catalog: %v", serr)
		}
		_ = s.applyCaps(s.cfg.Get().Settings)
		_ = s.bk.Reload()
	}
	s.dropScans()
	if oerr := s.openSession(true); oerr != nil {
		t.Errorf("opening the restored library: %v", oerr)
		if err == nil {
			err = oerr
		}
	}
	if err != nil {
		return nil, err
	}
	out := restoreResult{Snapshot: res.Snapshot, LibraryID: res.LibraryID, Assets: res.Assets}
	if sess := s.current(); sess != nil && sess.eng != nil && s.opt.Reconcile.Verify != nil {
		job, herr := s.startVerify(sess, VerifyRequest{Depth: "quick", Roles: []fsx.Role{fsx.RoleWorking, fsx.RolePicked}, AfterRestore: true})
		if herr == nil {
			out.VerifyJobID = &job.ID
			t.Infof("quick verify started: job %s", job.ID)
		} else {
			t.Infof("no quick verify now (%s): run it from Storage when the roots are online", herr.Message)
		}
	}
	return out, nil
}

// handover is backup.Handover: the daemon's side of the catalog swap.
type handover struct {
	s        *Service
	detached bool
	swapped  chan struct{}         // closed by Replace's swap callback: the catalog is closed
	attach   chan *catalog.Catalog // Attach's catalog, for the swap callback
	replaced chan error            // Replace's result
}

// Detach closes the session (engine, monitors) and starts C2's Library.Replace: from now on the
// catalog endpoints answer 503 unavailable. Replace closes the catalog itself and then waits in
// its swap callback until Attach, so Detach hands over no catalog. opMu stays held until the
// restore job has opened the new session.
func (h *handover) Detach(ctx context.Context) (*catalog.Catalog, error) {
	s := h.s
	s.opMu.Lock()
	s.closeSession()
	h.detached = true
	go func() {
		h.replaced <- s.lib.Replace(context.Background(), func(string) error {
			close(h.swapped)
			if c := <-h.attach; c != nil {
				// The library opens the installed file itself.
				if err := c.Close(); err != nil {
					s.logf("restore: closing the hand-over catalog: %v", err)
				}
			}
			return nil
		})
	}()
	select {
	case <-h.swapped:
		return nil, nil
	case err := <-h.replaced:
		// Replace failed before the swap (the catalog did not close): nothing was swapped. The
		// job reopens the session.
		h.replaced <- err
		return nil, err
	}
}

// Attach ends the swap: Replace opens the catalog that is installed now (the restored one, or
// the previous one after a failed restore).
func (h *handover) Attach(c *catalog.Catalog) {
	h.attach <- c
	if err := <-h.replaced; err != nil {
		h.s.logf("restore: reopening the catalog: %v", err)
	}
}
