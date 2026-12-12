package storageapi

import (
	"context"
	"encoding/json"
	"errors"
	"net/http"
	"path/filepath"
	"syscall"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server"
	"okphotos/internal/server/config"
	"okphotos/internal/sqlite"
)

// rootJSON is the root object of docs/API.md 8.1.
type rootJSON struct {
	Role          string           `json:"role"`
	Path          *string          `json:"path"`
	State         string           `json:"state"`
	Since         time.Time        `json:"since"`
	Error         *string          `json:"error"`
	Marker        *markerJSON      `json:"marker"`
	Assets        int64            `json:"assets"`
	Bytes         int64            `json:"bytes"`
	FreeBytesHint *int64           `json:"free_bytes_hint"`
	Transfers     int              `json:"transfers"`
	Probe         *fsx.ProbeResult `json:"probe"`
}

type markerJSON struct {
	LibraryID string    `json:"library_id"`
	Role      string    `json:"role"`
	CreatedAt time.Time `json:"created_at"`
}

// rootsBody is the body of GET /api/storage/roots.
func (s *Service) rootsBody(ctx context.Context) (map[string]any, error) {
	f := s.cfg.Get()
	sess := s.current()
	counts := map[string][2]int64{}
	if sess != nil {
		err := sess.cat.View(ctx, func(conn *sqlite.Conn) error {
			rows := conn.Query("SELECT tier, count(*), ifnull(sum(size), 0) FROM assets WHERE tier IN ('working', 'picked') GROUP BY tier")
			for rows.Next() {
				counts[rows.Text(0)] = [2]int64{rows.Int64(1), rows.Int64(2)}
			}
			return rows.Err()
		})
		if err != nil {
			return nil, err
		}
	}
	var libID any
	if id := s.lib.ID(); id != "" {
		libID = id
	}
	roots := make([]rootJSON, 0, 3)
	for _, role := range fsx.Roles {
		rj := rootJSON{Role: string(role), State: "unset", Since: events0(s.started), Transfers: f.Settings.TransfersPerRoot}
		if p := f.Roots.Get(string(role)); p != "" {
			p := p
			rj.Path, rj.State = &p, string(fsx.StatusOffline)
			var v fsx.Volume
			if sess != nil {
				v = sess.vols[role]
			}
			if v != nil {
				st := v.State()
				rj.State, rj.Since = string(st.Status), events0(st.Since)
				if st.Reason != "" {
					r := st.Reason
					rj.Error = &r
				}
				if m := st.Marker; m != nil {
					rj.Marker = &markerJSON{LibraryID: m.LibraryID, Role: string(m.Role), CreatedAt: m.CreatedAt.UTC()}
				}
				if st.Status == fsx.StatusOnline {
					if free, err := v.FreeSpace(); err == nil {
						rj.FreeBytesHint = &free
					}
				}
				s.mu.Lock()
				if pr := s.probes[role]; pr != nil && pr.Path.Equal(v.Path()) {
					c := *pr
					rj.Probe = &c
				}
				s.mu.Unlock()
			} else {
				r := "not opened (no library)"
				rj.Error = &r
			}
			c := counts[string(role)]
			rj.Assets, rj.Bytes = c[0], c[1]
		}
		roots = append(roots, rj)
	}
	return map[string]any{"library_id": libID, "roots": roots}, nil
}

func events0(t time.Time) time.Time { return t.UTC().Truncate(time.Second) }

// GET /api/storage/roots
func (s *Service) getRoots(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	body, err := s.rootsBody(r.Context())
	if err != nil {
		s.fail(w, r, err)
		return
	}
	server.WriteJSON(w, http.StatusOK, body)
}

func rootInvalid(role fsx.Role, reason, msg string) *server.HTTPError {
	return server.NewError(http.StatusBadRequest, "root_invalid", msg).With("param", string(role)).With("reason", reason)
}

// markerState is what a directory holds for a role of a library.
type markerState int

const (
	markerMatches markerState = iota
	markerNone
	markerForeign
)

// checkMarker reads the marker of path for the role of library id, through fsx.
func checkMarker(path fsx.RootPath, id string, role fsx.Role) (markerState, error) {
	d, err := fsx.Open(fsx.Config{Path: path, LibraryID: id, Role: role})
	if err != nil {
		return markerNone, err
	}
	err = d.Online()
	switch {
	case err == nil:
		return markerMatches, nil
	case errors.Is(err, fsx.ErrMarkerMissing):
		return markerNone, nil
	case d.State().Status == fsx.StatusForeign:
		return markerForeign, nil
	}
	return markerNone, err
}

// markerFailure keeps absolute paths and raw marker contents out of the response.
// The daemon log has the full cause; Settings gets the failed step and OS reason.
func (s *Service) markerFailure(role fsx.Role, path fsx.RootPath, action string, err error) string {
	s.logf("PUT /api/storage/roots: %s %s marker at %s: %q", action, role, path, err)
	msg := "Cannot " + action + " " + fsx.MarkerRel + " in the " + string(role) + " folder"
	var fe *fsx.Error
	if errors.As(err, &fe) && fe.Step != "" {
		msg += " (" + fe.Step + ")"
	}
	var errno syscall.Errno
	switch {
	case errors.As(err, &errno):
		msg += ": " + errno.Error()
	case errors.Is(err, fsx.ErrStalled):
		msg += ": storage stopped responding"
	case errors.Is(err, fsx.ErrExists):
		msg += ": file already exists"
	}
	return msg + ". See the daemon log."
}

// PUT /api/storage/roots {working, picked, backup, create_markers} (docs/API.md 8.1). The first
// successful call creates the library.
func (s *Service) putRoots(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		Working       *string `json:"working"`
		Picked        *string `json:"picked"`
		Backup        *string `json:"backup"`
		CreateMarkers *bool   `json:"create_markers"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	want := map[fsx.Role]*string{fsx.RoleWorking: req.Working, fsx.RolePicked: req.Picked, fsx.RoleBackup: req.Backup}
	for _, role := range fsx.Roles {
		if want[role] == nil {
			server.WriteError(w, server.BadRequest(string(role), "the "+string(role)+" path is required"))
			return
		}
	}
	create := req.CreateMarkers != nil && *req.CreateMarkers

	s.opMu.Lock()
	defer s.opMu.Unlock()
	ctx := r.Context()
	cur := s.cfg.Get()
	libID := s.lib.ID()
	newLib := libID == ""
	if newLib {
		libID = fsx.NewLibraryID()
	}
	paths := map[fsx.Role]fsx.RootPath{}
	changed := map[fsx.Role]bool{}
	for _, role := range fsx.Roles {
		p := *want[role]
		if p == "" || !filepath.IsAbs(p) || filepath.Clean(p) != p {
			server.WriteError(w, rootInvalid(role, fsx.ReasonNotAbsolute, "the "+string(role)+" path must be an absolute, clean path"))
			return
		}
		rp, err := rootPath(p)
		if err != nil {
			server.WriteError(w, rootInvalid(role, fsx.ReasonNotAbsolute, err.Error()))
			return
		}
		paths[role] = rp
		changed[role] = newLib || cur.Roots.Get(string(role)) != p
	}
	// A path that did not change is not checked again: its root may be offline right now.
	for _, role := range fsx.Roles {
		if !changed[role] {
			continue
		}
		if err := fsx.CheckRootDir(paths[role]); err != nil {
			var pe *fsx.RootPathError
			reason := fsx.ReasonNotFound
			if errors.As(err, &pe) {
				reason = pe.Reason
			}
			server.WriteError(w, rootInvalid(role, reason, "the "+string(role)+" path: "+reason))
			return
		}
	}
	if err := fsx.CheckRoots(paths, s.state, s.srv.CacheDir()); err != nil {
		var pe *fsx.RootPathError
		if errors.As(err, &pe) {
			server.WriteError(w, rootInvalid(pe.Role, pe.Reason, err.Error()))
			return
		}
		s.fail(w, r, err)
		return
	}
	// Markers of the changed paths.
	var foreign, inUse, missing []string
	stored := map[string]int64{}
	if !newLib {
		if err := s.lib.Use(func(c *catalog.Catalog) error {
			return c.View(ctx, func(conn *sqlite.Conn) error {
				rows := conn.Query("SELECT tier, count(*) FROM assets WHERE tier IN ('working', 'picked') GROUP BY tier")
				for rows.Next() {
					stored[rows.Text(0)] = rows.Int64(1)
				}
				return rows.Err()
			})
		}); err != nil {
			s.fail(w, r, err)
			return
		}
	}
	for _, role := range fsx.Roles {
		if !changed[role] {
			continue
		}
		st, err := checkMarker(paths[role], libID, role)
		if err != nil {
			msg := s.markerFailure(role, paths[role], "read", err)
			server.WriteError(w, rootInvalid(role, "marker_unreadable", msg))
			return
		}
		switch st {
		case markerForeign:
			foreign = append(foreign, string(role))
		case markerNone:
			if !newLib && stored[string(role)] > 0 {
				inUse = append(inUse, string(role))
			} else {
				missing = append(missing, string(role))
			}
		}
	}
	switch {
	case len(foreign) > 0:
		server.WriteError(w, server.NewError(http.StatusConflict, "root_foreign",
			"a path holds the marker of another library or role").With("roles", foreign))
		return
	case len(inUse) > 0:
		server.WriteError(w, server.NewError(http.StatusConflict, "root_in_use",
			"assets are stored on this tier; a new path must carry the tier's marker (the mount point moved)").With("roles", inUse))
		return
	case len(missing) > 0 && !create:
		server.WriteError(w, server.NewError(http.StatusConflict, "marker_missing",
			"a path has no OKPhotos marker; confirm that it is really mounted and send create_markers").With("roles", missing))
		return
	}
	anyChange := false
	for _, role := range fsx.Roles {
		anyChange = anyChange || changed[role]
	}
	probeJobs := []map[string]string{}
	if anyChange {
		if newLib {
			if err := s.lib.Create(ctx, libID); err != nil {
				s.fail(w, r, err)
				return
			}
			s.logf("library %s created", libID)
		}
		for _, role := range missing {
			rp := paths[fsx.Role(role)]
			if _, err := fsx.InitRoot(fsx.Config{Path: rp, LibraryID: libID, Role: fsx.Role(role)}); err != nil {
				msg := s.markerFailure(fsx.Role(role), rp, "create", err)
				server.WriteError(w, server.NewError(http.StatusInternalServerError, "internal_error", msg).With("param", role))
				return
			}
		}
		_, err := s.cfg.Update(func(f *config.File) error {
			for _, role := range fsx.Roles {
				f.Roots.Set(string(role), *want[role])
			}
			if newLib {
				// docs/API.md 10: the originals cap is fixed when the library is created.
				if free, err := s.opt.FreeBytes(s.srv.CacheDir()); err == nil {
					f.Settings.Cache.OriginalsCapBytes = config.OriginalsCapFor(free)
				}
			}
			return nil
		})
		if err != nil {
			s.fail(w, r, s.configError(err))
			return
		}
		if newLib {
			_ = s.applyCaps(s.cfg.Get().Settings)
		}
		if err := s.lib.Use(func(c *catalog.Catalog) error { return s.syncCatalogConfig(ctx, c) }); err != nil {
			s.logf("copying the root paths into the catalog: %v", err)
		}
		if err := s.reopen(); err != nil {
			s.fail(w, r, err)
			return
		}
		sess := s.current()
		for _, role := range fsx.Roles {
			if !changed[role] || sess == nil || sess.vols[role] == nil || sess.vols[role].Online() != nil {
				continue
			}
			job, herr := s.startProbe(role)
			if herr == nil {
				probeJobs = append(probeJobs, map[string]string{"role": string(role), "job_id": job.ID})
			}
		}
		if newLib {
			s.pub.Publish(eventsSettings())
		}
	}
	body, err := s.rootsBody(ctx)
	if err != nil {
		s.fail(w, r, err)
		return
	}
	body["probe_jobs"] = probeJobs
	server.WriteJSON(w, http.StatusOK, body)
}

// configError maps a config.json validation failure of the root paths.
func (s *Service) configError(err error) error {
	var fe *config.FieldError
	if errors.As(err, &fe) {
		if fe.Reason != "" {
			return server.NewError(http.StatusBadRequest, "root_invalid", fe.Message).With("param", fe.Param).With("reason", fe.Reason)
		}
		return server.BadRequest(fe.Param, fe.Message)
	}
	return err
}

// POST /api/storage/roots/probe {role} → 202 {job_id} (job kind storage_probe).
func (s *Service) postProbe(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		Role *string `json:"role"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.Role == nil || !fsx.Role(*req.Role).Valid() {
		server.WriteError(w, server.BadRequest("role", "role must be working, picked or backup"))
		return
	}
	job, herr := s.startProbe(fsx.Role(*req.Role))
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	server.WriteJobStarted(w, job, nil)
}

// startProbe starts the probe of a configured, online root (docs/API.md 8.1). The result is
// kept as the root's `probe`.
func (s *Service) startProbe(role fsx.Role) (jobs.Job, *server.HTTPError) {
	sess := s.current()
	var v fsx.Volume
	if sess != nil {
		v = sess.vols[role]
	}
	if v == nil || v.Online() != nil {
		return jobs.Job{}, rootOffline(string(role))
	}
	opt := s.opt.Probe
	return s.startJob(jobs.KindStorageProbe, jobs.Refs{"role": string(role)}, func(ctx context.Context, t *jobs.Task) (any, error) {
		t.SetUnit(jobs.UnitSteps)
		t.Progress(0, 9, "probe")
		done := make(chan fsx.ProbeResult, 1)
		go func() { done <- v.Probe(opt) }()
		select {
		case res := <-done:
			s.mu.Lock()
			s.probes[role] = &res
			s.mu.Unlock()
			t.Progress(int64(len(res.Steps)), int64(len(res.Steps)), "")
			t.Infof("probe of the %s root: ok=%v", role, res.OK)
			return res, nil
		case <-ctx.Done():
			// The probe cannot be interrupted; it finishes (and removes its directory) alone.
			return nil, ctx.Err()
		}
	})
}

// loadProbes takes the last successful probe of each role from the job history, so the
// results survive a restart.
func (s *Service) loadProbes() {
	for _, j := range s.jm.List(jobs.Filter{Kinds: []jobs.Kind{jobs.KindStorageProbe}, States: []jobs.State{jobs.Done}}) {
		var res fsx.ProbeResult
		if len(j.Result) == 0 || json.Unmarshal(j.Result, &res) != nil || !res.Role.Valid() {
			continue
		}
		if s.probes[res.Role] == nil {
			r := res
			s.probes[res.Role] = &r
		}
	}
}
